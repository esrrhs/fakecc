#include "fakecc/opt.h"
#include "fakecc/codegen.h"
#include "fakecc/ast.h"
#include "fakecc/cfg.h"
#include "fakecc/common.h"
#include "fakecc/domtree.h"
#include "fakecc/ir.h"
#include "fakecc/mem2reg.h"
#include "fakecc/scalar_opt.h"
#include "fakecc/regalloc.h"
#include "fakecc/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_opt_o2_mode;

/* Optimization pipeline (per function):                                */
/*   [opt_mem2reg]  →  scalar_cleanup  →  reg_alloc                     */
/*                                                                      */
/* Only -O0 skips mem2reg and pins scalars to the stack.  -g is         */
/* orthogonal: it adds IR_DBG_VALUE markers that no other pass observes.*/

static void pin_scalar_allocas(IRFunction *fn) {
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op != IR_ALLOCA) continue;
        if (inst->alloca_bytes > 0) continue;
        int w = inst->width > 0 ? inst->width : 4;
        if (w < 8 && !inst->is_float) {
            /* Keep natural width but align stack slot to at least width. */
            inst->alloca_bytes = w;
        } else {
            inst->alloca_bytes = w;
        }
        if (inst->alloca_bytes < 1) inst->alloca_bytes = 8;
    }
}

/* Pull all IR_DBG_VALUE markers out of fn->insts into `out` (realloc'd,
 * *nout entries).  Compacts fn->insts in place to remove them.  Each
 * marker records `pos` = the number of real (non-marker) instructions that
 * precede it, so it can be put back at the exact same spot afterwards.
 * Must run AFTER scalar_cleanup, whose scalar_renumber already remaps each
 * marker's value ref to the compacted id space. */
static void extract_markers(IRFunction *fn, ExtractedMarker **out, int *nout) {
    *out = NULL;
    *nout = 0;
    int pos = 0;
    size_t w = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_DBG_VALUE) {
            fn->insts.data[w++] = *in;
            pos++;
            continue;
        }
        *out = xrealloc(*out, ((size_t)*nout + 1) * sizeof(ExtractedMarker));
        (*out)[*nout].var = (int)in->imm;
        (*out)[*nout].value = in->a;
        (*out)[*nout].addr_slot = (in->d == 1) ? in->b : -1;
        (*out)[*nout].pos = pos;
        (*out)[*nout].is_const = (in->d == 2);
        (*out)[*nout].const_imm = (in->d == 2) ? in->float_imm : 0;
        (*nout)++;
    }
    fn->insts.len = w;
}

/* Re-insert extracted markers at the exact positions they were extracted
 * from.  `pos` is the number of real instructions preceding each marker, so
 * we walk the (marker-free) array with a real-instruction counter and drop
 * each marker back where it belongs.  Must run AFTER regalloc so the
 * instruction layout the allocator saw is byte-for-byte what codegen emits
 * (the markers themselves emit no code). */
static void reinsert_markers(IRFunction *fn, ExtractedMarker *markers, int nmarkers) {
    IRInstArray out;
    out.len = 0;
    out.cap = fn->insts.len + (size_t)nmarkers;
    out.data = xmalloc(out.cap * sizeof(IRInst));
    int mi = 0; /* next marker to insert */
    int real = 0; /* real instructions emitted so far */
    for (size_t i = 0; i < fn->insts.len; i++) {
        /* Emit any markers whose position matches the current real count. */
        while (mi < nmarkers && markers[mi].pos == real) {
            IRInst marker;
            memset(&marker, 0, sizeof(marker));
            marker.op = IR_DBG_VALUE;
            marker.dst = -1;
            marker.imm = markers[mi].var;
            marker.a = markers[mi].is_const ? -1 : markers[mi].value;
            marker.b = markers[mi].addr_slot;
            marker.d = markers[mi].is_const ? 2
                     : (markers[mi].addr_slot >= 0) ? 1 : -1;
            marker.float_imm = markers[mi].is_const ? markers[mi].const_imm : 0;
            if (out.len >= out.cap) { out.cap *= 2; out.data = xrealloc(out.data, out.cap * sizeof(IRInst)); }
            out.data[out.len++] = marker;
            mi++;
        }
        if (out.len >= out.cap) { out.cap *= 2; out.data = xrealloc(out.data, out.cap * sizeof(IRInst)); }
        out.data[out.len++] = fn->insts.data[i];
        real++;
    }
    /* Trailing markers (position == total real instruction count). */
    while (mi < nmarkers && markers[mi].pos == real) {
        IRInst marker;
        memset(&marker, 0, sizeof(marker));
        marker.op = IR_DBG_VALUE;
        marker.dst = -1;
        marker.imm = markers[mi].var;
        marker.a = markers[mi].is_const ? -1 : markers[mi].value;
        marker.b = markers[mi].addr_slot;
        marker.d = markers[mi].is_const ? 2
                 : (markers[mi].addr_slot >= 0) ? 1 : -1;
        marker.float_imm = markers[mi].is_const ? markers[mi].const_imm : 0;
        if (out.len >= out.cap) { out.cap *= 2; out.data = xrealloc(out.data, out.cap * sizeof(IRInst)); }
        out.data[out.len++] = marker;
        mi++;
    }
    free(fn->insts.data);
    fn->insts = out;
}

static int fn_uses_va_arg(const IRFunction *fn) {
    if (!fn) return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CALL && in->call_name
            && strcmp(in->call_name, "va_arg") == 0)
            return 1;
    }
    return 0;
}

/* R11 is normally an ordinary allocatable GP register at -O2.  A few
 * lowering paths use it as an unconditional scratch register, though, so
 * keep it out of those functions' color set.  This is deliberately
 * function-local: reserving R11 for every function needlessly increases
 * pressure in ordinary arithmetic loops. */
static int fn_needs_r11_scratch(const IRFunction *fn) {
    if (!fn) return 0;
    if (fn->needs_apply || fn->needs_apply_args) return 1;
    if (fn_uses_va_arg(fn)) return 1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ADDO || in->op == IR_SUBO || in->op == IR_MULO
            || in->op == IR_JMP_PTR || in->op == IR_ASM)
            return 1;
        if (in->op == IR_CALL && in->call_name) {
            if (strstr(in->call_name, "clrsb") != NULL)
                return 1;
        }
    }
    return 0;
}

/* ================================================================== */
/* Shared IR helpers for -O1 middle-end passes                        */
/* ================================================================== */

static void opt_push_inst(IRInstArray *a, IRInst inst) {
    if (a->len >= a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->data = xrealloc(a->data, a->cap * sizeof(IRInst));
    }
    a->data[a->len++] = inst;
}

static void opt_push_inst_p(IRInstArray *a, const IRInst *inst) {
    if (a->len >= a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->data = xrealloc(a->data, a->cap * sizeof(IRInst));
    }
    a->data[a->len++] = *inst;
}

static void opt_push_range(IRInstArray *a, const IRInst *src, size_t n) {
    if (n == 0) return;
    if (a->len + n > a->cap) {
        size_t ncap = a->cap ? a->cap : 32;
        while (ncap < a->len + n) ncap *= 2;
        a->cap = ncap;
        a->data = xrealloc(a->data, a->cap * sizeof(IRInst));
    }
    memcpy(a->data + a->len, src, n * sizeof(IRInst));
    a->len += n;
}

static void opt_set_value_meta(IRFunction *fn, int v, int width,
                               int is_unsigned, int is_float) {
    if (!fn || !fn->value_width || v < 0) return;
    if (v >= fn->value_meta_cap) {
        int old_cap = fn->value_meta_cap;
        int grow = old_cap ? old_cap : 32;
        while (grow <= v) grow *= 2;
        fn->value_width = xrealloc(fn->value_width, (size_t)grow * sizeof(int));
        fn->value_is_unsigned = xrealloc(fn->value_is_unsigned, (size_t)grow * sizeof(int));
        fn->value_is_float = xrealloc(fn->value_is_float, (size_t)grow * sizeof(int));
        for (int i = old_cap; i < grow; i++) {
            fn->value_width[i] = 4;
            fn->value_is_unsigned[i] = 0;
            fn->value_is_float[i] = 0;
        }
        fn->value_meta_cap = grow;
    }
    fn->value_width[v] = width;
    fn->value_is_unsigned[v] = is_unsigned;
    fn->value_is_float[v] = is_float;
}

static int opt_val_width(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_width || v < 0 || v >= fn->value_meta_cap) return 4;
    return fn->value_width[v];
}

static int opt_val_unsigned(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_is_unsigned || v < 0 || v >= fn->value_meta_cap) return 0;
    return fn->value_is_unsigned[v];
}

static int opt_val_float(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_is_float || v < 0 || v >= fn->value_meta_cap) return 0;
    return fn->value_is_float[v];
}

static int opt_val_is_ld(const IRFunction *fn, IRValue v) {
    int f = opt_val_float(fn, v);
    if (!f || f == 4) return 0;
    return opt_val_width(fn, v) == 16;
}

static int opt_op_vec_store(IROpcode op) {
    return op == IR_VADD || op == IR_VSUB || op == IR_VMUL || op == IR_VDIV
        || op == IR_VBAND || op == IR_VBOR || op == IR_VBXOR
        || op == IR_VNARROW;
}

static void opt_free_inst_aux(IRInst *in) {
    free(in->call_name);
    free(in->call_args);
    free(in->call_arg_on_stack);
    free(in->call_arg_nbytes);
    if (in->asm_constraints) {
        for (int k = 0; k < in->call_nargs; k++) free(in->asm_constraints[k]);
        free(in->asm_constraints);
    }
    free(in->asm_clobbers);
    in->call_name = NULL;
    in->call_args = NULL;
    in->call_arg_on_stack = NULL;
    in->call_arg_nbytes = NULL;
    in->asm_constraints = NULL;
    in->asm_clobbers = NULL;
}

static IRInst opt_make_inst(IROpcode op, IRValue dst, IRValue a, IRValue b,
                            int64_t imm, int width, int is_unsigned,
                            int is_float, SourceLoc loc) {
    IRInst in;
    memset(&in, 0, sizeof(in));
    in.op = op;
    in.dst = dst;
    in.a = a;
    in.b = b;
    in.c = -1;
    in.d = -1;
    in.call_callee = -1;
    in.imm = imm;
    in.width = width;
    in.is_unsigned = is_unsigned;
    in.is_float = is_float;
    in.loc = loc;
    return in;
}

/* ================================================================== */
/* opt_sroa — Scalar Replacement of Aggregates                        */
/*                                                                     */
/* Splits non-escaping small pinned allocas whose accesses are all at */
/* known constant byte offsets into individual unpinned scalar        */
/* allocas, so mem2reg promotes struct fields directly into SSA regs. */
/* Aligned 8-byte integer loads/stores that span two 4-byte integer   */
/* fields (e.g. 16-byte struct copy / register-pair return) are split */
/* into two 4-byte field operations (which peephole folds away).      */
/* ================================================================== */

typedef struct SroaField {
    int off;
    int width;
    int is_float;
    int is_unsigned;
    int has_fp_pun;
    IRValue new_alloca;
} SroaField;

typedef struct SroaInfo {
    IRValue alloca_v;
    int bytes;
    int eligible;
    int n_acc;
    SroaField acc[32];
    int n_fields;
    SroaField fields[16];
} SroaInfo;

static int sroa_add_access(SroaInfo *si, int off, int width,
                           int is_float, int is_unsigned) {
    for (int i = 0; i < si->n_acc; i++) {
        if (si->acc[i].off == off && si->acc[i].width == width) {
            if (si->acc[i].is_float != is_float) {
                /* Union int/float pun of identical 4- or 8-byte span: store
                 * canonical bits in an integer scalar slot and use IR_BITCAST. */
                if ((width == 4 || width == 8)
                    && (is_float == 0 || is_float == 1)
                    && (si->acc[i].is_float == 0 || si->acc[i].is_float == 1)) {
                    si->acc[i].is_float = 0;
                    si->acc[i].is_unsigned = 1;
                    si->acc[i].has_fp_pun = 1;
                    return 1;
                }
                return 0;
            }
            return 1;
        }
    }
    if (si->n_acc >= 32) return 0;
    si->acc[si->n_acc].off = off;
    si->acc[si->n_acc].width = width;
    si->acc[si->n_acc].is_float = is_float;
    si->acc[si->n_acc].is_unsigned = is_unsigned;
    si->acc[si->n_acc].has_fp_pun = 0;
    si->acc[si->n_acc].new_alloca = -1;
    si->n_acc++;
    return 1;
}

static int sroa_find_field(const SroaInfo *si, int off, int width) {
    for (int i = 0; i < si->n_fields; i++) {
        if (si->fields[i].off == off && si->fields[i].width == width)
            return i;
    }
    return -1;
}

static int sroa_build_partition(SroaInfo *si) {
    if (!si->eligible || si->n_acc == 0) return 0;

    /* Identify aligned 8-byte accesses overlapping 4-byte integer sub-accesses:
     *   - pure integer 8-byte span (no fp pun): split into (off,4) + (off+4,4)
     *   - fp-punned 8-byte union (e.g. CVar.data_ = {i64, f64, i32}): keep as
     *     a single 8-byte integer field and absorb any low-32 (off,4) access. */
    char split8[32];
    char absorb4[32];
    memset(split8, 0, sizeof(split8));
    memset(absorb4, 0, sizeof(absorb4));
    for (int i = 0; i < si->n_acc; i++) {
        if (si->acc[i].width != 8) continue;
        int o8 = si->acc[i].off;
        int has_sub4 = 0;
        int has_sub4_hi = 0;
        int bad_sub = 0;
        for (int j = 0; j < si->n_acc; j++) {
            if (i == j) continue;
            int oj = si->acc[j].off;
            int wj = si->acc[j].width;
            if (oj + wj <= o8 || oj >= o8 + 8) continue;
            if (!si->acc[j].is_float && wj == 4 && oj == o8)
                has_sub4 = 1;
            else if (!si->acc[j].is_float && wj == 4 && oj == o8 + 4)
                has_sub4_hi = 1;
            else
                bad_sub = 1;
        }
        if (bad_sub) return 0;
        if (si->acc[i].is_float || si->acc[i].has_fp_pun) {
            if (has_sub4_hi) return 0;
            if (has_sub4) {
                si->acc[i].is_float = 0;
                si->acc[i].is_unsigned = 1;
                si->acc[i].has_fp_pun = 1;
                for (int j = 0; j < si->n_acc; j++) {
                    if (j != i && !si->acc[j].is_float && si->acc[j].width == 4
                        && si->acc[j].off == o8)
                        absorb4[j] = 1;
                }
            }
        } else if (has_sub4 || has_sub4_hi) {
            split8[i] = 1;
        }
    }

    si->n_fields = 0;
    for (int i = 0; i < si->n_acc; i++) {
        if (absorb4[i]) continue;
        if (split8[i]) {
            int o8 = si->acc[i].off;
            int offs[2] = { o8, o8 + 4 };
            for (int k = 0; k < 2; k++) {
                if (sroa_find_field(si, offs[k], 4) >= 0) continue;
                if (si->n_fields >= 16) return 0;
                si->fields[si->n_fields].off = offs[k];
                si->fields[si->n_fields].width = 4;
                si->fields[si->n_fields].is_float = 0;
                si->fields[si->n_fields].is_unsigned = 0;
                si->fields[si->n_fields].has_fp_pun = 0;
                si->fields[si->n_fields].new_alloca = -1;
                si->n_fields++;
            }
        } else {
            int idx = sroa_find_field(si, si->acc[i].off, si->acc[i].width);
            if (idx >= 0) {
                if (si->fields[idx].is_float != si->acc[i].is_float) return 0;
                continue;
            }
            if (si->n_fields >= 16) return 0;
            si->fields[si->n_fields] = si->acc[i];
            si->fields[si->n_fields].new_alloca = -1;
            si->n_fields++;
        }
    }

    /* Verify all resulting scalar fields are strictly pairwise disjoint. */
    for (int i = 0; i < si->n_fields; i++) {
        int a0 = si->fields[i].off;
        int a1 = a0 + si->fields[i].width;
        for (int j = i + 1; j < si->n_fields; j++) {
            int b0 = si->fields[j].off;
            int b1 = b0 + si->fields[j].width;
            if (a0 < b1 && b0 < a1) return 0;
        }
    }
    return si->n_fields > 0;
}

static int fn_has_setjmp_or_asm(const IRFunction *fn) {
    if (!fn) return 0;
    int has_laddr = 0, has_jmp_ptr = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LONGJMP || in->op == IR_ASM || in->op == IR_FRAME_ADDR)
            return 1;
        if (in->op == IR_LADDR) has_laddr = 1;
        else if (in->op == IR_JMP_PTR) has_jmp_ptr = 1;
        if (in->op == IR_CALL && in->call_name) {
            if (strcmp(in->call_name, "setjmp") == 0
                || strcmp(in->call_name, "_setjmp") == 0
                || strcmp(in->call_name, "__builtin_setjmp") == 0
                || strcmp(in->call_name, "sigsetjmp") == 0
                || strcmp(in->call_name, "longjmp") == 0
                || strcmp(in->call_name, "_longjmp") == 0
                || strcmp(in->call_name, "__builtin_longjmp") == 0)
                return 1;
        }
    }
    if (has_laddr && !has_jmp_ptr) return 1;
    return 0;
}

static int fn_has_nonlocal_cf(const IRFunction *fn) {
    if (!fn) return 0;
    if (fn_has_setjmp_or_asm(fn)) return 1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LADDR || in->op == IR_JMP_PTR)
            return 1;
    }
    return 0;
}

static int opt_sroa(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    /* Functions with setjmp/longjmp/inline asm intentionally pin allocas to
     * the stack; computed-goto functions have full CFG edges and are safe. */
    if (fn_has_setjmp_or_asm(fn)) return 0;

    /* Collect candidate small pinned allocas. */
    int *alloca_idx = xmalloc((size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) alloca_idx[v] = -1;

    SroaInfo *cands = NULL;
    int ncands = 0, cap_cands = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->alloca_bytes > 0 && in->alloca_bytes <= 64
            && in->imm < 32 && in->dst >= 0 && in->dst < nv) {
            if (ncands >= cap_cands) {
                cap_cands = cap_cands ? cap_cands * 2 : 8;
                cands = xrealloc(cands, (size_t)cap_cands * sizeof(SroaInfo));
            }
            memset(&cands[ncands], 0, sizeof(SroaInfo));
            cands[ncands].alloca_v = in->dst;
            cands[ncands].bytes = in->alloca_bytes;
            cands[ncands].eligible = 1;
            alloca_idx[in->dst] = ncands;
            ncands++;
        }
    }
    if (ncands == 0) {
        free(alloca_idx);
        return 0;
    }

    /* Build single-def counts & integer const table. */
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    memset(def_cnt, 0, (size_t)nv * sizeof(int));
    memset(is_const, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op))
            def_cnt[in->dst]++;
        if (in->op == IR_CALL) {
            if (in->b >= 0 && in->b < nv) def_cnt[in->b]++;
            if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
            if (in->d >= 0 && in->d < nv) def_cnt[in->d]++;
        } else if (ir_op_with_overflow(in->op)) {
            if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
        }
        if (in->op == IR_CONST && !in->is_float && in->dst >= 0 && in->dst < nv) {
            is_const[in->dst] = 1;
            cval[in->dst] = in->imm;
        }
    }

    /* Propagate (alloca_cand_index, const_byte_offset) through ADDR/COPY/ADD. */
    int *ptr_ci = xmalloc((size_t)nv * sizeof(int));
    int *ptr_off = xmalloc((size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) { ptr_ci[v] = -1; ptr_off[v] = 0; }

    for (int pass = 0; pass < 4; pass++) {
        int ch = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            int d = in->dst;
            if (d < 0 || d >= nv || def_cnt[d] != 1) continue;
            if (in->op == IR_ADDR && in->a >= 0 && in->a < nv) {
                int ci = alloca_idx[in->a];
                if (ci >= 0 && ptr_ci[d] != ci) {
                    ptr_ci[d] = ci;
                    ptr_off[d] = 0;
                    ch = 1;
                }
            } else if (in->op == IR_COPY && in->a >= 0 && in->a < nv) {
                int ci = ptr_ci[in->a];
                if (ci >= 0 && ptr_ci[d] != ci) {
                    ptr_ci[d] = ci;
                    ptr_off[d] = ptr_off[in->a];
                    ch = 1;
                }
            } else if (in->op == IR_ADD && !in->is_float
                       && in->a >= 0 && in->a < nv && in->b >= 0 && in->b < nv) {
                if (ptr_ci[in->a] >= 0 && is_const[in->b] && def_cnt[in->b] == 1) {
                    int ci = ptr_ci[in->a];
                    int64_t noff = (int64_t)ptr_off[in->a] + cval[in->b];
                    if (noff >= 0 && noff <= 64 && ptr_ci[d] != ci) {
                        ptr_ci[d] = ci;
                        ptr_off[d] = (int)noff;
                        ch = 1;
                    }
                } else if (ptr_ci[in->b] >= 0 && is_const[in->a] && def_cnt[in->a] == 1) {
                    int ci = ptr_ci[in->b];
                    int64_t noff = (int64_t)ptr_off[in->b] + cval[in->a];
                    if (noff >= 0 && noff <= 64 && ptr_ci[d] != ci) {
                        ptr_ci[d] = ci;
                        ptr_off[d] = (int)noff;
                        ch = 1;
                    }
                }
            }
        }
        if (!ch) break;
    }

    /* Check every instruction for escapes or non-scalar accesses. */
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE
            || in->op == IR_ALLOCA)
            continue;
        if (in->op == IR_ADDR) {
            if (in->a >= 0 && in->a < nv && alloca_idx[in->a] >= 0) {
                int ci = alloca_idx[in->a];
                if (in->dst < 0 || in->dst >= nv || ptr_ci[in->dst] != ci)
                    cands[ci].eligible = 0;
            }
            continue;
        }
        if ((in->op == IR_COPY || in->op == IR_ADD) && in->dst >= 0 && in->dst < nv
            && ptr_ci[in->dst] >= 0) {
            /* Derived pointer: check both operands aren't from a different alloca. */
            continue;
        }
        if (in->op == IR_LOAD_PTR && in->a >= 0 && in->a < nv && ptr_ci[in->a] >= 0) {
            int ci = ptr_ci[in->a];
            int off = ptr_off[in->a];
            int w = in->width;
            int isf = opt_val_float(fn, in->dst);
            if (in->is_volatile || opt_val_is_ld(fn, in->dst) || isf > 1
                || (w != 1 && w != 2 && w != 4 && w != 8)
                || off < 0 || off + w > cands[ci].bytes
                || !sroa_add_access(&cands[ci], off, w, isf ? 1 : 0, in->is_unsigned)) {
                cands[ci].eligible = 0;
            }
            continue;
        }
        if (in->op == IR_STORE_PTR && in->a >= 0 && in->a < nv && ptr_ci[in->a] >= 0) {
            /* If the stored VALUE itself is a pointer to an alloca, that alloca escapes. */
            if (in->b >= 0 && in->b < nv && ptr_ci[in->b] >= 0)
                cands[ptr_ci[in->b]].eligible = 0;
            int ci = ptr_ci[in->a];
            int off = ptr_off[in->a];
            int w = in->width;
            int isf = opt_val_float(fn, in->b);
            if (in->is_volatile || opt_val_is_ld(fn, in->b) || isf > 1
                || (w != 1 && w != 2 && w != 4 && w != 8)
                || off < 0 || off + w > cands[ci].bytes
                || !sroa_add_access(&cands[ci], off, w, isf ? 1 : 0, in->is_unsigned)) {
                cands[ci].eligible = 0;
            }
            continue;
        }
        /* Any other use of a tracked pointer or alloca kills eligibility. */
        if (in->a >= 0 && in->a < nv) {
            if (ptr_ci[in->a] >= 0) cands[ptr_ci[in->a]].eligible = 0;
            if (alloca_idx[in->a] >= 0) cands[alloca_idx[in->a]].eligible = 0;
        }
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv) {
            if (ptr_ci[in->b] >= 0) cands[ptr_ci[in->b]].eligible = 0;
            if (alloca_idx[in->b] >= 0) cands[alloca_idx[in->b]].eligible = 0;
        }
        if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv) {
            if (ptr_ci[in->dst] >= 0) cands[ptr_ci[in->dst]].eligible = 0;
        }
        if (in->op == IR_RETURN) {
            if (in->c >= 0 && in->c < nv && ptr_ci[in->c] >= 0) cands[ptr_ci[in->c]].eligible = 0;
            if (in->d >= 0 && in->d < nv && ptr_ci[in->d] >= 0) cands[ptr_ci[in->d]].eligible = 0;
        }
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv
                && ptr_ci[in->call_callee] >= 0)
                cands[ptr_ci[in->call_callee]].eligible = 0;
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv && ptr_ci[av] >= 0)
                    cands[ptr_ci[av]].eligible = 0;
            }
        }
    }

    int fn_has_cf_or_call = 0;
    size_t fn_nreal = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_DBG_VALUE) continue;
        fn_nreal++;
        if (op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
            || op == IR_JMP_PTR || op == IR_CALL) {
            fn_has_cf_or_call = 1;
        }
    }

    /* Partition eligible allocas into scalar fields. */
    int any_sroa = 0;
    for (int ci = 0; ci < ncands; ci++) {
        if (!sroa_build_partition(&cands[ci])) {
            cands[ci].eligible = 0;
            continue;
        }
        /* Straight-line, call-free, non-static tiny functions with non-union
         * structs are already folded by opt_local_mem while keeping their stack
         * slot for pointer debug info. */
        if (!fn->is_static && !fn_has_cf_or_call && fn_nreal <= 25) {
            int has_pun = 0;
            for (int f = 0; f < cands[ci].n_fields; f++) {
                if (cands[ci].fields[f].has_fp_pun) {
                    has_pun = 1;
                    break;
                }
            }
            if (!has_pun) {
                cands[ci].eligible = 0;
                continue;
            }
        }
        any_sroa = 1;
        for (int f = 0; f < cands[ci].n_fields; f++) {
            IRValue sv = fn->next_value_id++;
            cands[ci].fields[f].new_alloca = sv;
            opt_set_value_meta(fn, sv, cands[ci].fields[f].width,
                               cands[ci].fields[f].is_unsigned,
                               cands[ci].fields[f].is_float);
        }
    }

    if (!any_sroa) {
        free(ptr_ci); free(ptr_off);
        free(def_cnt); free(is_const); free(cval);
        free(alloca_idx); free(cands);
        return 0;
    }

    /* An array (or other aggregate) whose every byte is a constant store
     * is about to lose its frame slot.  Keep the image on the debug
     * variable so DWARF can describe it with DW_OP_implicit_value.  This
     * does not change which instructions are rewritten. */
    if (fn->num_dbg_vars > 0) {
        for (int ci = 0; ci < ncands; ci++) {
            SroaInfo *si = &cands[ci];
            if (!si->eligible) continue;
            int vi = -1;
            for (size_t dv = 0; dv < fn->num_dbg_vars; dv++) {
                if (fn->dbg_vars[dv].alloca_ssa == si->alloca_v) {
                    vi = (int)dv;
                    break;
                }
            }
            if (vi < 0) continue;
            IRDebugVar *dv = &fn->dbg_vars[vi];
            int nbytes = dv->width > 0 ? dv->width : si->bytes;
            if (nbytes <= 0 || nbytes > 256 || nbytes != si->bytes) continue;
            unsigned char *img = xmalloc((size_t)nbytes);
            char *filled = xmalloc((size_t)nbytes);
            memset(img, 0, (size_t)nbytes);
            memset(filled, 0, (size_t)nbytes);
            int ok = 1;
            for (size_t i = 0; i < fn->insts.len && ok; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op != IR_STORE_PTR || in->a < 0 || in->a >= nv) continue;
                if (ptr_ci[in->a] != ci) continue;
                int off = ptr_off[in->a];
                int w = in->width;
                if (in->b < 0 || in->b >= nv || !is_const[in->b]
                    || in->is_float || w < 1 || off < 0 || off + w > nbytes) {
                    ok = 0;
                    break;
                }
                uint64_t bits = (uint64_t)cval[in->b];
                for (int b = 0; b < w; b++) {
                    img[off + b] = (unsigned char)(bits >> (8 * b));
                    filled[off + b] = 1;
                }
            }
            if (ok) {
                for (int b = 0; b < nbytes; b++) {
                    if (!filled[b]) { ok = 0; break; }
                }
            }
            if (ok) {
                free(dv->const_bytes);
                dv->const_bytes = img;
                dv->const_len = nbytes;
            } else {
                free(img);
            }
            free(filled);
        }
    }

    /* Rebuild instruction array: replace SROA'd allocas at their declaration
     * points with their scalar allocas, and rewrite LOAD_PTR / STORE_PTR. */
    IRInstArray out;
    out.data = NULL; out.len = 0; out.cap = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst in = fn->insts.data[i];
        if (in.op == IR_ALLOCA && in.dst >= 0 && in.dst < nv
            && alloca_idx[in.dst] >= 0 && cands[alloca_idx[in.dst]].eligible) {
            SroaInfo *si = &cands[alloca_idx[in.dst]];
            for (int f = 0; f < si->n_fields; f++) {
                IRInst al = opt_make_inst(IR_ALLOCA, si->fields[f].new_alloca,
                                          -1, -1, 0, si->fields[f].width,
                                          si->fields[f].is_unsigned,
                                          si->fields[f].is_float, in.loc);
                opt_push_inst(&out, al);
            }
            continue;
        }
        if (in.op == IR_LOAD_PTR && in.a >= 0 && in.a < nv
            && ptr_ci[in.a] >= 0 && cands[ptr_ci[in.a]].eligible) {
            SroaInfo *si = &cands[ptr_ci[in.a]];
            int off = ptr_off[in.a];
            int fi = sroa_find_field(si, off, in.width);
            if (fi >= 0) {
                int dst_f = opt_val_float(fn, in.dst) ? 1 : 0;
                if (dst_f != si->fields[fi].is_float) {
                    /* Bitcast load between integer union storage and float/double. */
                    IRValue raw = fn->next_value_id++;
                    opt_set_value_meta(fn, raw, in.width, 1, si->fields[fi].is_float);
                    opt_push_inst(&out, opt_make_inst(IR_LOAD, raw,
                                                      si->fields[fi].new_alloca, -1, 0,
                                                      in.width, 1,
                                                      si->fields[fi].is_float, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_BITCAST, in.dst, raw, -1, 0,
                                                      in.width, in.is_unsigned,
                                                      dst_f, in.loc));
                } else {
                    in.op = IR_LOAD;
                    in.a = si->fields[fi].new_alloca;
                    opt_push_inst(&out, in);
                }
            } else if (in.width == 4 && !opt_val_float(fn, in.dst)
                       && sroa_find_field(si, off, 8) >= 0) {
                /* Low 32-bit int read of an 8-byte union field (e.g. data_.b). */
                int f8 = sroa_find_field(si, off, 8);
                IRValue v8 = fn->next_value_id++;
                opt_set_value_meta(fn, v8, 8, 1, 0);
                opt_push_inst(&out, opt_make_inst(IR_LOAD, v8,
                                                  si->fields[f8].new_alloca, -1, 0,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_TRUNC, in.dst, v8, -1, 0,
                                                  4, in.is_unsigned, 0, in.loc));
            } else {
                /* Split 8-byte integer load into two 4-byte loads + pack. */
                int f_lo = sroa_find_field(si, off, 4);
                int f_hi = sroa_find_field(si, off + 4, 4);
                IRValue v_lo = fn->next_value_id++;
                IRValue v_hi = fn->next_value_id++;
                IRValue v_lo64 = fn->next_value_id++;
                IRValue v_hi64 = fn->next_value_id++;
                IRValue v_c32 = fn->next_value_id++;
                IRValue v_hish = fn->next_value_id++;
                opt_set_value_meta(fn, v_lo, 4, 1, 0);
                opt_set_value_meta(fn, v_hi, 4, 1, 0);
                opt_set_value_meta(fn, v_lo64, 8, 1, 0);
                opt_set_value_meta(fn, v_hi64, 8, 1, 0);
                opt_set_value_meta(fn, v_c32, 8, 1, 0);
                opt_set_value_meta(fn, v_hish, 8, 1, 0);
                opt_push_inst(&out, opt_make_inst(IR_LOAD, v_lo, si->fields[f_lo].new_alloca, -1, 0, 4, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_LOAD, v_hi, si->fields[f_hi].new_alloca, -1, 0, 4, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_ZEXT, v_lo64, v_lo, -1, 4, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_ZEXT, v_hi64, v_hi, -1, 4, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, v_c32, -1, -1, 32, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_SHL, v_hish, v_hi64, v_c32, 0, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_BOR, in.dst, v_lo64, v_hish, 0, 8, 1, 0, in.loc));
            }
            continue;
        }
        if (in.op == IR_STORE_PTR && in.a >= 0 && in.a < nv
            && ptr_ci[in.a] >= 0 && cands[ptr_ci[in.a]].eligible) {
            SroaInfo *si = &cands[ptr_ci[in.a]];
            int off = ptr_off[in.a];
            if (in.b >= 0 && in.b < nv && def_cnt[in.b] > 1) {
                /* Snapshot multi-def phi value before running a second
                 * mem2reg so a later phi update cannot clobber the stored value. */
                IRValue snap = fn->next_value_id++;
                opt_set_value_meta(fn, snap, opt_val_width(fn, in.b),
                                   opt_val_unsigned(fn, in.b),
                                   opt_val_float(fn, in.b));
                opt_push_inst(&out, opt_make_inst(IR_COPY, snap, in.b, -1, 0,
                                                  opt_val_width(fn, in.b),
                                                  opt_val_unsigned(fn, in.b),
                                                  opt_val_float(fn, in.b), in.loc));
                in.b = snap;
            }
            int fi = sroa_find_field(si, off, in.width);
            if (fi >= 0) {
                int src_f = opt_val_float(fn, in.b) ? 1 : 0;
                if (src_f != si->fields[fi].is_float) {
                    IRValue raw = fn->next_value_id++;
                    opt_set_value_meta(fn, raw, in.width, 1, si->fields[fi].is_float);
                    opt_push_inst(&out, opt_make_inst(IR_BITCAST, raw, in.b, -1, 0,
                                                      in.width, 1,
                                                      si->fields[fi].is_float, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_STORE, -1,
                                                      si->fields[fi].new_alloca, raw, 0,
                                                      in.width, 1,
                                                      si->fields[fi].is_float, in.loc));
                } else {
                    in.op = IR_STORE;
                    in.a = si->fields[fi].new_alloca;
                    opt_push_inst(&out, in);
                }
            } else if (in.width == 4 && !opt_val_float(fn, in.b)
                       && sroa_find_field(si, off, 8) >= 0) {
                /* Low 32-bit int write into an 8-byte union field (e.g. data_.b). */
                int f8 = sroa_find_field(si, off, 8);
                IRValue old8 = fn->next_value_id++;
                IRValue cmask = fn->next_value_id++;
                IRValue hi8 = fn->next_value_id++;
                IRValue lo8 = fn->next_value_id++;
                IRValue comb = fn->next_value_id++;
                opt_set_value_meta(fn, old8, 8, 1, 0);
                opt_set_value_meta(fn, cmask, 8, 1, 0);
                opt_set_value_meta(fn, hi8, 8, 1, 0);
                opt_set_value_meta(fn, lo8, 8, 1, 0);
                opt_set_value_meta(fn, comb, 8, 1, 0);
                opt_push_inst(&out, opt_make_inst(IR_LOAD, old8,
                                                  si->fields[f8].new_alloca, -1, 0,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, cmask, -1, -1,
                                                  (int64_t)0xFFFFFFFF00000000ULL,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_BAND, hi8, old8, cmask, 0,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_ZEXT, lo8, in.b, -1, 4,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_BOR, comb, hi8, lo8, 0,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE, -1,
                                                  si->fields[f8].new_alloca, comb, 0,
                                                  8, 1, 0, in.loc));
            } else {
                /* Split 8-byte integer store into two 4-byte stores. */
                int f_lo = sroa_find_field(si, off, 4);
                int f_hi = sroa_find_field(si, off + 4, 4);
                IRValue v_lo = fn->next_value_id++;
                IRValue v_c32 = fn->next_value_id++;
                IRValue v_hi64 = fn->next_value_id++;
                IRValue v_hi = fn->next_value_id++;
                opt_set_value_meta(fn, v_lo, 4, 1, 0);
                opt_set_value_meta(fn, v_c32, 8, 1, 0);
                opt_set_value_meta(fn, v_hi64, 8, 1, 0);
                opt_set_value_meta(fn, v_hi, 4, 1, 0);
                opt_push_inst(&out, opt_make_inst(IR_TRUNC, v_lo, in.b, -1, 0, 4, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE, -1, si->fields[f_lo].new_alloca, v_lo, 0, 4, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, v_c32, -1, -1, 32, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_SHR, v_hi64, in.b, v_c32, 0, 8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_TRUNC, v_hi, v_hi64, -1, 0, 4, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE, -1, si->fields[f_hi].new_alloca, v_hi, 0, 4, 1, 0, in.loc));
            }
            continue;
        }
        opt_push_inst(&out, in);
    }

    free(fn->insts.data);
    fn->insts = out;

    free(ptr_ci); free(ptr_off);
    free(def_cnt); free(is_const); free(cval);
    free(alloca_idx); free(cands);
    return 1;
}

/* ================================================================== */
/* opt_inline — Static Function Inlining                              */
/* ================================================================== */

static int inline_count_params(const IRFunction *fn) {
    int n = 0;
    while ((size_t)n < fn->insts.len && fn->insts.data[n].op == IR_PARAM) n++;
    return n;
}

static int fn_is_inline_candidate(const IRFunction *fn, int *out_body_size) {
    if (!fn || !fn->is_static || !fn->name) return 0;
    if (fn->is_variadic || fn->is_naked || fn->is_noinline || fn->has_dyn_alloca
        || fn->needs_apply || fn->needs_apply_args || fn->is_weak
        || fn->ret_is_complex_ld || fn->ret_x87_bytes
        || fn->is_constructor || fn->is_destructor)
        return 0;
    if (fn->ret_is_struct) {
        if (fn->ret_reg_n < 0 || fn->ret_reg_n > 2) return 0;
        if (fn->ret_reg_n > 0) {
            for (int k = 0; k < fn->ret_reg_n; k++) {
                if (fn->ret_reg_cls[k] != SYSV_CLS_INTEGER) return 0;
            }
            if (fn->ret_reg_n == 1) {
                int w = fn->ret_width;
                if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
            } else {
                int hi_w = fn->ret_width - 8;
                if (hi_w != 1 && hi_w != 2 && hi_w != 4 && hi_w != 8) return 0;
            }
        }
    }
    int nparams = inline_count_params(fn);
    for (int p = 0; p < nparams; p++) {
        const IRInst *pi = &fn->insts.data[p];
        if (pi->force_stack || pi->alloca_bytes > 8 || pi->align16) return 0;
        if (opt_val_is_ld(fn, pi->dst)) return 0;
    }
    int size = 0;
    for (size_t i = (size_t)nparams; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        switch (in->op) {
        case IR_ASM:
        case IR_LADDR:
        case IR_JMP_PTR:
        case IR_LONGJMP:
        case IR_FRAME_ADDR:
        case IR_RETURN_ADDR:
        case IR_DYN_ALLOCA:
        case IR_STACK_SAVE:
        case IR_STACK_RESTORE:
        case IR_PARAM:
            return 0;
        case IR_RETURN:
            if (in->x87_pair || in->c >= 0 || in->d >= 0 || in->align16) return 0;
            if (in->a >= 0 && opt_val_is_ld(fn, in->a)) return 0;
            if (fn->ret_is_struct && fn->ret_reg_n > 0 && in->a < 0) {
                /* Bare forwarded return: require preceding bare IR_CALL. */
                if (i == (size_t)nparams) return 0;
                const IRInst *prev = &fn->insts.data[i - 1];
                if (prev->op != IR_CALL || prev->dst >= 0 || prev->a >= 0
                    || prev->imm != 0 || prev->x87_pair)
                    return 0;
            }
            size++;
            break;
        case IR_LABEL:
        case IR_DBG_VALUE:
            break;
        default:
            if (in->op == IR_CALL && in->call_name) {
                if (strcmp(in->call_name, fn->name) == 0)
                    return 0; /* direct recursion */
                if (strcmp(in->call_name, "setjmp") == 0
                    || strcmp(in->call_name, "_setjmp") == 0
                    || strcmp(in->call_name, "__builtin_setjmp") == 0
                    || strcmp(in->call_name, "sigsetjmp") == 0
                    || strcmp(in->call_name, "longjmp") == 0
                    || strcmp(in->call_name, "_longjmp") == 0
                    || strcmp(in->call_name, "__builtin_longjmp") == 0)
                    return 0;
            }
            size++;
            break;
        }
    }
    if (out_body_size) *out_body_size = size;
    return 1;
}

static int callsite_can_inline(const IRFunction *caller,
                               const IRFunction *callee,
                               size_t call_idx, int *ret_mode_out) {
    const IRInst *call = &caller->insts.data[call_idx];
    if (call->op != IR_CALL || call->call_callee >= 0 || !call->call_name)
        return 0;
    if (strcmp(call->call_name, callee->name) != 0) return 0;
    if (call->call_is_variadic || call->x87_pair || call->c >= 0 || call->d >= 0
        || call->align16 != 0)
        return 0;

    int nparams = inline_count_params(callee);
    if (call->call_nargs != nparams) return 0;
    for (int k = 0; k < nparams; k++) {
        if (call->call_arg_on_stack
            && (call->call_arg_on_stack[k] & (CALL_ARG_BLOB | CALL_ARG_AGG | CALL_ARG_HFA)))
            return 0;
        IRValue av = call->call_args[k];
        IRValue pv = callee->insts.data[k].dst;
        if (av < 0 || av >= caller->next_value_id || pv < 0 || pv >= callee->next_value_id)
            return 0;
        int af = opt_val_float(caller, av), pf = opt_val_float(callee, pv);
        if (af != pf) return 0;
        if (opt_val_is_ld(caller, av)) return 0;
        if (opt_val_width(caller, av) != opt_val_width(callee, pv))
            return 0;
    }

    /* ret_mode:
     *   0 = void / memory sret
     *   1 = scalar capture into call->dst
     *   2 = direct_ret_slot (store 1-2 eightbytes into *call->a)
     *   3 = 1-2 reg struct capture into call->dst (/ call->b)
     *   4 = forwarded struct return (call immediately followed by bare IR_RETURN) */
    if (!callee->ret_is_struct) {
        if (call->a >= 0 || call->b >= 0) return 0;
        if (call->dst < 0) {
            *ret_mode_out = 0;
            return 1;
        }
        if (opt_val_is_ld(caller, call->dst)) return 0;
        int cf = opt_val_float(caller, call->dst);
        int cw = opt_val_width(caller, call->dst);
        /* Verify every return in callee matches caller's dst type. */
        for (size_t i = 0; i < callee->insts.len; i++) {
            const IRInst *ri = &callee->insts.data[i];
            if (ri->op != IR_RETURN) continue;
            if (ri->a < 0) return 0;
            if (opt_val_float(callee, ri->a) != cf) return 0;
            if (opt_val_width(callee, ri->a) != cw) return 0;
        }
        *ret_mode_out = 1;
        return 1;
    }
    if (callee->ret_reg_n == 0) {
        if (call->dst >= 0 || call->a >= 0 || call->b >= 0) return 0;
        *ret_mode_out = 0;
        return 1;
    }
    /* 1-2 eightbyte INTEGER struct return */
    if (call->dst < 0 && call->a >= 0 && call->b < 0
        && call->imm == callee->ret_reg_n) {
        *ret_mode_out = 2;
        return 1;
    }
    if (call->dst >= 0 && call->a < 0
        && ((callee->ret_reg_n == 1 && call->b < 0)
            || (callee->ret_reg_n == 2 && call->b >= 0))) {
        *ret_mode_out = 3;
        return 1;
    }
    if (call->dst < 0 && call->a < 0 && call->b < 0 && call->imm == 0
        && caller->ret_is_struct && caller->ret_reg_n == callee->ret_reg_n
        && call_idx + 1 < caller->insts.len
        && caller->insts.data[call_idx + 1].op == IR_RETURN
        && caller->insts.data[call_idx + 1].a < 0) {
        *ret_mode_out = 4;
        return 1;
    }
    return 0;
}

static IRValue inline_map_val(const IRValue *vmap, int ncallee_vals, IRValue v) {
    if (v < 0 || v >= ncallee_vals) return v;
    return vmap[v];
}

static int inline_map_lbl(const int *lmap, int ncallee_lbls, int l) {
    if (l < 0 || l >= ncallee_lbls) return l;
    return lmap[l];
}

static void inline_one_callsite(IRFunction *caller, const IRFunction *callee,
                                size_t call_idx, int ret_mode) {
    IRInst call = caller->insts.data[call_idx];
    int nparams = inline_count_params(callee);
    int ncv = callee->next_value_id;
    int ncl = callee->next_label_id;

    IRValue *vmap = xmalloc((size_t)(ncv > 0 ? ncv : 1) * sizeof(IRValue));
    for (int v = 0; v < ncv; v++) {
        IRValue nv = caller->next_value_id++;
        vmap[v] = nv;
        opt_set_value_meta(caller, nv, opt_val_width(callee, v),
                           opt_val_unsigned(callee, v),
                           opt_val_float(callee, v));
    }

    int *lmap = xmalloc((size_t)(ncl > 0 ? ncl : 1) * sizeof(int));
    for (int l = 0; l < ncl; l++) lmap[l] = caller->next_label_id++;
    int ret_label = caller->next_label_id++;

    /* Separate hoisted entry allocas from the inlined body. */
    IRInstArray hoisted_allocas;
    hoisted_allocas.data = NULL; hoisted_allocas.len = 0; hoisted_allocas.cap = 0;

    IRInstArray body;
    body.data = NULL; body.len = 0; body.cap = 0;

    /* Bind params via COPY at the callsite. */
    for (int k = 0; k < nparams; k++) {
        const IRInst *pi = &callee->insts.data[k];
        IRInst cp = opt_make_inst(IR_COPY, vmap[pi->dst], call.call_args[k], -1,
                                  0, pi->width ? pi->width : opt_val_width(callee, pi->dst),
                                  pi->is_unsigned, opt_val_float(callee, pi->dst),
                                  call.loc);
        opt_push_inst(&body, cp);
    }

    /* Clone callee body instructions. */
    for (size_t i = (size_t)nparams; i < callee->insts.len; i++) {
        IRInst in = callee->insts.data[i];
        if (in.op == IR_DBG_VALUE) continue;

        /* Hoist alloca instructions to caller entry so stack frames don't grow
         * inside loops and alloca_off stays well-formed. */
        if (in.op == IR_ALLOCA) {
            in.dst = inline_map_val(vmap, ncv, in.dst);
            in.call_name = NULL; in.call_args = NULL;
            in.call_arg_on_stack = NULL; in.call_arg_nbytes = NULL;
            in.asm_constraints = NULL; in.asm_clobbers = NULL;
            opt_push_inst(&hoisted_allocas, in);
            continue;
        }

        /* Handle bare forwarded call+return inside callee (e.g. call_closure, op_add). */
        size_t ret_at = i + 1;
        while (ret_at < callee->insts.len
               && callee->insts.data[ret_at].op == IR_DBG_VALUE)
            ret_at++;
        if (in.op == IR_CALL && in.dst < 0 && in.a < 0 && in.imm == 0 && !in.x87_pair
            && ret_at < callee->insts.len && callee->insts.data[ret_at].op == IR_RETURN
            && callee->insts.data[ret_at].a < 0 && callee->ret_is_struct && callee->ret_reg_n > 0) {
            /* Clone the call, forwarding caller's return destination! */
            in.call_name = in.call_name ? xstrdup(in.call_name) : NULL;
            if (in.call_nargs > 0 && in.call_args) {
                IRValue *na = xmalloc((size_t)in.call_nargs * sizeof(IRValue));
                for (int k = 0; k < in.call_nargs; k++)
                    na[k] = inline_map_val(vmap, ncv, in.call_args[k]);
                in.call_args = na;
            } else {
                in.call_args = NULL;
            }
            if (in.call_nargs > 0 && in.call_arg_on_stack) {
                unsigned char *ns = xmalloc((size_t)in.call_nargs);
                memcpy(ns, in.call_arg_on_stack, (size_t)in.call_nargs);
                in.call_arg_on_stack = ns;
            } else {
                in.call_arg_on_stack = NULL;
            }
            if (in.call_nargs > 0 && in.call_arg_nbytes) {
                int *nb = xmalloc((size_t)in.call_nargs * sizeof(int));
                memcpy(nb, in.call_arg_nbytes, (size_t)in.call_nargs * sizeof(int));
                in.call_arg_nbytes = nb;
            } else {
                in.call_arg_nbytes = NULL;
            }
            in.call_callee = inline_map_val(vmap, ncv, in.call_callee);
            if (ret_mode == 2) {
                in.dst = -1;
                in.a = call.a;
                in.b = -1;
                in.imm = call.imm;
            } else if (ret_mode == 3) {
                in.dst = call.dst;
                in.a = -1;
                in.b = call.b;
                in.imm = 0;
            }
            opt_push_inst(&body, in);
            if (ret_mode == 4) {
                IRInst ret = opt_make_inst(IR_RETURN, -1, -1, -1, 0, 0, 0, 0, call.loc);
                opt_push_inst(&body, ret);
            } else {
                opt_push_inst(&body, opt_make_inst(IR_BR, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
            }
            i = ret_at; /* consumed the paired IR_RETURN */
            continue;
        }

        if (in.op == IR_RETURN) {
            IRValue ra = inline_map_val(vmap, ncv, in.a);
            IRValue rb = inline_map_val(vmap, ncv, in.b);
            if (ret_mode == 4) {
                in.a = ra;
                in.b = rb;
                in.c = -1;
                in.d = -1;
                opt_push_inst(&body, in);
            } else if (ret_mode == 1) {
                int rw = opt_val_width(caller, call.dst);
                int ru = opt_val_unsigned(caller, call.dst);
                int rf = opt_val_float(caller, call.dst);
                opt_push_inst(&body, opt_make_inst(IR_COPY, call.dst, ra, -1, 0, rw, ru, rf, call.loc));
                opt_push_inst(&body, opt_make_inst(IR_BR, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
            } else if (ret_mode == 2) {
                int w0 = (callee->ret_reg_n == 1) ? callee->ret_width : 8;
                opt_push_inst(&body, opt_make_inst(IR_STORE_PTR, -1, call.a, ra, 0, w0, 1, 0, call.loc));
                if (callee->ret_reg_n == 2 && rb >= 0) {
                    int w1 = callee->ret_width - 8;
                    IRValue c8 = caller->next_value_id++;
                    IRValue p8 = caller->next_value_id++;
                    opt_set_value_meta(caller, c8, 8, 1, 0);
                    opt_set_value_meta(caller, p8, 8, 1, 0);
                    opt_push_inst(&body, opt_make_inst(IR_CONST, c8, -1, -1, 8, 8, 1, 0, call.loc));
                    opt_push_inst(&body, opt_make_inst(IR_ADD, p8, call.a, c8, 0, 8, 1, 0, call.loc));
                    opt_push_inst(&body, opt_make_inst(IR_STORE_PTR, -1, p8, rb, 0, w1, 1, 0, call.loc));
                }
                opt_push_inst(&body, opt_make_inst(IR_BR, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
            } else if (ret_mode == 3) {
                opt_push_inst(&body, opt_make_inst(IR_COPY, call.dst, ra, -1, 0,
                                                   opt_val_width(caller, call.dst), 1,
                                                   opt_val_float(caller, call.dst), call.loc));
                if (callee->ret_reg_n == 2 && call.b >= 0 && rb >= 0) {
                    opt_push_inst(&body, opt_make_inst(IR_COPY, call.b, rb, -1, 0,
                                                       opt_val_width(caller, call.b), 1,
                                                       opt_val_float(caller, call.b), call.loc));
                }
                opt_push_inst(&body, opt_make_inst(IR_BR, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
            } else {
                opt_push_inst(&body, opt_make_inst(IR_BR, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
            }
            continue;
        }

        /* Remap values & labels, and deep-copy aux buffers. */
        if (in.op == IR_LABEL || in.op == IR_BR) {
            in.imm = inline_map_lbl(lmap, ncl, (int)in.imm);
        } else if (in.op == IR_CBR) {
            in.a = inline_map_val(vmap, ncv, in.a);
            in.imm = inline_map_lbl(lmap, ncl, (int)in.imm);
            in.b = inline_map_lbl(lmap, ncl, in.b);
        } else if (in.op == IR_BR_TABLE) {
            in.a = inline_map_val(vmap, ncv, in.a);
            in.imm = inline_map_lbl(lmap, ncl, (int)in.imm);
            in.call_name = NULL;
            in.call_arg_on_stack = NULL;
            in.call_arg_nbytes = NULL;
            in.asm_constraints = NULL;
            in.asm_clobbers = NULL;
            if (in.call_nargs > 0 && in.call_args) {
                IRValue *nt = xmalloc((size_t)in.call_nargs * sizeof(IRValue));
                for (int k = 0; k < in.call_nargs; k++)
                    nt[k] = inline_map_lbl(lmap, ncl, in.call_args[k]);
                in.call_args = nt;
            } else {
                in.call_args = NULL;
            }
        } else {
            in.dst = inline_map_val(vmap, ncv, in.dst);
            in.a = inline_map_val(vmap, ncv, in.a);
            if (in.op != IR_CALL)
                in.b = inline_map_val(vmap, ncv, in.b);
            else
                in.b = inline_map_val(vmap, ncv, in.b);
            if (in.op == IR_CALL || ir_op_with_overflow(in.op)) {
                in.c = inline_map_val(vmap, ncv, in.c);
                in.d = inline_map_val(vmap, ncv, in.d);
            }
            if (in.call_name) in.call_name = xstrdup(in.call_name);
            if (in.op == IR_CALL) {
                in.call_callee = inline_map_val(vmap, ncv, in.call_callee);
                if (in.call_nargs > 0 && in.call_args) {
                    IRValue *na = xmalloc((size_t)in.call_nargs * sizeof(IRValue));
                    for (int k = 0; k < in.call_nargs; k++)
                        na[k] = inline_map_val(vmap, ncv, in.call_args[k]);
                    in.call_args = na;
                } else {
                    in.call_args = NULL;
                }
                if (in.call_nargs > 0 && in.call_arg_on_stack) {
                    unsigned char *ns = xmalloc((size_t)in.call_nargs);
                    memcpy(ns, in.call_arg_on_stack, (size_t)in.call_nargs);
                    in.call_arg_on_stack = ns;
                } else {
                    in.call_arg_on_stack = NULL;
                }
                if (in.call_nargs > 0 && in.call_arg_nbytes) {
                    int *nb = xmalloc((size_t)in.call_nargs * sizeof(int));
                    memcpy(nb, in.call_arg_nbytes, (size_t)in.call_nargs * sizeof(int));
                    in.call_arg_nbytes = nb;
                } else {
                    in.call_arg_nbytes = NULL;
                }
            }
        }
        opt_push_inst(&body, in);
    }

    if (ret_mode != 4) {
        opt_push_inst(&body, opt_make_inst(IR_LABEL, -1, -1, -1, ret_label, 0, 0, 0, call.loc));
    }

    /* Rebuild caller's instruction array:
     *   [caller params] [hoisted callee allocas] [before call] [inlined body] [after call] */
    int caller_nparams = inline_count_params(caller);
    IRInstArray out;
    out.data = NULL; out.len = 0;
    out.cap = caller->insts.len + hoisted_allocas.len + body.len;
    out.data = xmalloc((out.cap ? out.cap : 16) * sizeof(IRInst));

    opt_push_range(&out, caller->insts.data, (size_t)caller_nparams);
    opt_push_range(&out, hoisted_allocas.data, hoisted_allocas.len);
    if (call_idx > (size_t)caller_nparams)
        opt_push_range(&out, caller->insts.data + caller_nparams,
                       call_idx - (size_t)caller_nparams);
    opt_push_range(&out, body.data, body.len);
    size_t after_idx = (ret_mode == 4) ? (call_idx + 2) : (call_idx + 1);
    if (caller->insts.len > after_idx)
        opt_push_range(&out, caller->insts.data + after_idx,
                       caller->insts.len - after_idx);

    opt_free_inst_aux(&caller->insts.data[call_idx]);
    free(caller->insts.data);
    caller->insts = out;

    free(hoisted_allocas.data);
    free(body.data);
    free(vmap);
    free(lmap);
}

static size_t fn_real_insts(const IRFunction *fn) {
    size_t n = 0;
    for (size_t i = 0; i < fn->insts.len; i++)
        if (fn->insts.data[i].op != IR_DBG_VALUE) n++;
    return n;
}

static void opt_inline_module(IRModule *ir) {
    size_t nf = ir->functions.len;
    if (nf < 2) return;

    int *call_counts = xmalloc(nf * sizeof(int));
    int *cand_size = xmalloc(nf * sizeof(int));
    char *is_cand = xmalloc(nf);
    for (int round = 0; round < (g_opt_o2_mode ? 5 : 3); round++) {
        memset(call_counts, 0, nf * sizeof(int));
        for (size_t fi = 0; fi < nf; fi++) {
            is_cand[fi] = (char)fn_is_inline_candidate(&ir->functions.data[fi],
                                                       &cand_size[fi]);
        }
        /* Count direct call sites per static candidate across the module. */
        for (size_t fi = 0; fi < nf; fi++) {
            const IRFunction *caller = &ir->functions.data[fi];
            for (size_t ii = 0; ii < caller->insts.len; ii++) {
                const IRInst *in = &caller->insts.data[ii];
                if (in->op != IR_CALL || in->call_callee >= 0 || !in->call_name)
                    continue;
                for (size_t ci = 0; ci < nf; ci++) {
                    if (is_cand[ci] && strcmp(in->call_name, ir->functions.data[ci].name) == 0) {
                        call_counts[ci]++;
                        break;
                    }
                }
            }
        }

        int any_inlined = 0;
        for (size_t fi = 0; fi < nf; fi++) {
            IRFunction *caller = &ir->functions.data[fi];
            if (fn_real_insts(caller) > (g_opt_o2_mode ? 20000 : 1500)) continue;
            int caller_changed = 0;
            for (size_t ii = 0; ii < caller->insts.len; ii++) {
                if (fn_real_insts(caller) > (g_opt_o2_mode ? 25000 : 2000)) break;
                const IRInst *in = &caller->insts.data[ii];
                if (in->op != IR_CALL || in->call_callee >= 0 || !in->call_name)
                    continue;
                int target = -1;
                for (size_t ci = 0; ci < nf; ci++) {
                    if (ci == fi || !is_cand[ci]) continue;
                    if (strcmp(in->call_name, ir->functions.data[ci].name) == 0) {
                        target = (int)ci;
                        break;
                    }
                }
                if (target < 0) continue;
                int sz = cand_size[target];
                int cc = call_counts[target];
                /* General size/call-count heuristic (GCC -O1 style):
                 *   - tiny helpers (<= 40 insts): always inline
                 *   - medium helpers (<= 120 insts): inline if called <= 8 times
                 *   - larger helpers (<= 200 insts): inline if called <= 3 times
                 *   - larger switch-dispatch helpers (<= 380 insts, <= 2 calls): inline */
                int has_brt = 0;
                if (sz > 200 && sz <= 380 && cc <= 2) {
                    const IRFunction *cal = &ir->functions.data[target];
                    for (size_t ki = 0; ki < cal->insts.len; ki++) {
                        if (cal->insts.data[ki].op == IR_BR_TABLE) {
                            has_brt = 1;
                            break;
                        }
                    }
                }
                int ok_size;
                if (g_opt_o2_mode) {
                    ok_size = (sz <= 60)
                              || (sz <= 240 && cc <= 16)
                              || (sz <= 500 && cc <= 8)
                              || (sz <= 800 && cc <= 4)
                              || (sz <= 1200 && cc <= 2 && has_brt);
                } else {
                    /* GCC -O1 enables -finline-functions-called-once
                     * (max-inline-functions-called-once-insns = 4000): a static
                     * function with a single call site is inlined even when it
                     * is larger than the small-function limits. */
                    ok_size = (sz <= 40)
                              || (sz <= 120 && cc <= 8)
                              || (sz <= 200 && cc <= 3)
                              || (sz <= 380 && cc <= 2 && has_brt)
                              || (cc == 1 && sz <= 4000);
                }
                if (!ok_size) continue;
                int ret_mode = 0;
                if (!callsite_can_inline(caller, &ir->functions.data[target],
                                         ii, &ret_mode))
                    continue;
                inline_one_callsite(caller, &ir->functions.data[target],
                                    ii, ret_mode);
                caller_changed = 1;
                any_inlined = 1;
                /* Continue scanning after the newly inserted instructions;
                 * next round handles nested calls inside the inlined body. */
                ii += (size_t)sz;
                if (ii >= caller->insts.len) break;
            }
            if (caller_changed) {
                if (opt_sroa(caller))
                    opt_mem2reg(caller, 0);
                scalar_opt_o1(caller);
            }
        }
        if (!any_inlined) break;
    }

    free(call_counts);
    free(cand_size);
    free(is_cand);
}

/* ================================================================== */
/* Shared def-count / constant-table helpers for GVN / LICM / Mem     */
/* ================================================================== */

static void opt_build_def_counts(const IRFunction *fn, int *def_cnt,
                                 int *unique_def_idx, char *is_const,
                                 int64_t *cval) {
    int nv = fn->next_value_id;
    if (nv <= 0) return;
    size_t nvs = (size_t)nv;
    memset(def_cnt, 0, nvs * sizeof(int));
    if (unique_def_idx) {
        for (int v = 0; v < nv; v++) unique_def_idx[v] = -1;
    }
    if (is_const) memset(is_const, 0, nvs);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op)) {
            def_cnt[in->dst]++;
            if (unique_def_idx)
                unique_def_idx[in->dst] = (def_cnt[in->dst] == 1) ? (int)i : -2;
        }
        if (in->op == IR_CALL) {
            if (in->b >= 0 && in->b < nv) {
                def_cnt[in->b]++;
                if (unique_def_idx) unique_def_idx[in->b] = -2;
            }
            if (in->c >= 0 && in->c < nv) {
                def_cnt[in->c]++;
                if (unique_def_idx) unique_def_idx[in->c] = -2;
            }
            if (in->d >= 0 && in->d < nv) {
                def_cnt[in->d]++;
                if (unique_def_idx) unique_def_idx[in->d] = -2;
            }
        } else if (ir_op_with_overflow(in->op)) {
            if (in->c >= 0 && in->c < nv) {
                def_cnt[in->c]++;
                if (unique_def_idx)
                    unique_def_idx[in->c] = (def_cnt[in->c] == 1) ? (int)i : -2;
            }
        }
        if (is_const && in->op == IR_CONST && !in->is_float
            && in->dst >= 0 && in->dst < nv) {
            is_const[in->dst] = 1;
            cval[in->dst] = in->imm;
        }
    }
    if (is_const) {
        for (int v = 0; v < nv; v++) {
            if (is_const[v] && def_cnt[v] != 1) is_const[v] = 0;
        }
    }
}

/* ================================================================== */
/* opt_gvn — Local + Dominator-Tree Global Value Numbering / CSE      */
/* ================================================================== */

typedef struct GvnEntry {
    IROpcode op;
    int width;
    int is_unsigned;
    int is_float;
    int a_is_const;
    int b_is_const;
    int64_t a_key;
    int64_t b_key;
    int64_t imm;
    const char *sym;
    IRValue orig_a;
    IRValue orig_b;
    IRValue leader;
    int blk; /* defining CFG block (sticky GADDR CSE) */
} GvnEntry;

typedef struct GvnCtx {
    IRFunction *fn;
    const CFG *cfg;
    const DomTree *dt;
    const int *def_cnt;
    const char *is_const;
    const int64_t *cval;
    IRValue *vn;
    int *vn_undo;
    size_t vn_undo_len;
    size_t vn_undo_cap;
    GvnEntry *g_tbl;
    size_t g_len;
    size_t g_cap;
    GvnEntry *l_tbl;
    size_t l_len;
    size_t l_cap;
    /* Function-wide GADDR/FADDR leaders; filtered by dominance at use. */
    GvnEntry *sym_tbl;
    size_t sym_len;
    size_t sym_cap;
    int changed;
} GvnCtx;

static int gvn_op_pure(IROpcode op) {
    switch (op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_DIV: case IR_MOD:
    case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_ROL:
    case IR_NEG: case IR_BNOT:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: case IR_FCMP:
    case IR_SITOFP: case IR_FPTOSI: case IR_FPEXT: case IR_FPTRUNC:
    case IR_GADDR: case IR_FADDR:
        return 1;
    default:
        return 0;
    }
}

static int gvn_op_comm(IROpcode op) {
    return op == IR_ADD || op == IR_MUL || op == IR_BAND || op == IR_BOR
        || op == IR_BXOR || op == IR_EQ || op == IR_NE
        || op == IR_FADD || op == IR_FMUL;
}

static int gvn_entry_eq(const GvnEntry *x, const GvnEntry *y) {
    if (x->op != y->op || x->width != y->width
        || x->is_unsigned != y->is_unsigned || x->is_float != y->is_float
        || x->a_is_const != y->a_is_const || x->b_is_const != y->b_is_const
        || x->a_key != y->a_key || x->b_key != y->b_key || x->imm != y->imm)
        return 0;
    if (x->sym || y->sym) {
        if (!x->sym || !y->sym) return 0;
        return strcmp(x->sym, y->sym) == 0;
    }
    return 1;
}

static void gvn_push(GvnEntry **tbl, size_t *len, size_t *cap, GvnEntry e) {
    if (*len >= *cap) {
        *cap = *cap ? *cap * 2 : 32;
        *tbl = xrealloc(*tbl, *cap * sizeof(GvnEntry));
    }
    (*tbl)[(*len)++] = e;
}

static void gvn_set_vn(GvnCtx *ctx, IRValue v, IRValue leader) {
    if (ctx->vn_undo_len >= ctx->vn_undo_cap) {
        ctx->vn_undo_cap = ctx->vn_undo_cap ? ctx->vn_undo_cap * 2 : 64;
        ctx->vn_undo = xrealloc(ctx->vn_undo, ctx->vn_undo_cap * sizeof(int));
    }
    ctx->vn_undo[ctx->vn_undo_len++] = v;
    ctx->vn[v] = leader;
}

static void gvn_dfs(GvnCtx *ctx, int b) {
    size_t saved_g = ctx->g_len;
    size_t saved_vn = ctx->vn_undo_len;

    const CFGBlock *blk = &ctx->cfg->blocks[b];
    int nv = ctx->fn->next_value_id;

    for (size_t i = blk->start; i < blk->end; i++) {
        IRInst *in = &ctx->fn->insts.data[i];

        /* Any write to a value invalidates local CSE entries reading it. */
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op)) {
            IRValue wd = in->dst;
            size_t w = 0;
            for (size_t k = 0; k < ctx->l_len; k++) {
                if (ctx->l_tbl[k].orig_a == wd || ctx->l_tbl[k].orig_b == wd
                    || ctx->l_tbl[k].leader == wd)
                    continue;
                ctx->l_tbl[w++] = ctx->l_tbl[k];
            }
            ctx->l_len = w;
        }
        if (in->op == IR_CALL) {
            IRValue rv[3] = { in->b, in->c, in->d };
            for (int r = 0; r < 3; r++) {
                if (rv[r] < 0) continue;
                size_t w = 0;
                for (size_t k = 0; k < ctx->l_len; k++) {
                    if (ctx->l_tbl[k].orig_a == rv[r] || ctx->l_tbl[k].orig_b == rv[r]
                        || ctx->l_tbl[k].leader == rv[r])
                        continue;
                    ctx->l_tbl[w++] = ctx->l_tbl[k];
                }
                ctx->l_len = w;
            }
        }

        /* Identical scalar float/double constants: reuse a dominating
         * definition instead of reloading the same .rodata value. */
        if (in->op == IR_CONST && in->is_float && in->width != 16
            && in->dst >= 0 && in->dst < nv && ctx->def_cnt[in->dst] == 1
            && !opt_val_is_ld(ctx->fn, in->dst)
            && opt_val_float(ctx->fn, in->dst) <= 1) {
            GvnEntry e;
            memset(&e, 0, sizeof(e));
            e.op = IR_CONST;
            e.width = in->width ? in->width : 8;
            e.is_float = 1;
            e.imm = in->float_imm;
            e.leader = in->dst;
            e.a_key = -1;
            e.b_key = -1;
            e.blk = b;
            IRValue found = -1;
            for (size_t k = 0; k < ctx->g_len; k++) {
                if (gvn_entry_eq(&ctx->g_tbl[k], &e)) { found = ctx->g_tbl[k].leader; break; }
            }
            if (found < 0) {
                for (size_t k = 0; k < ctx->l_len; k++) {
                    if (gvn_entry_eq(&ctx->l_tbl[k], &e)) { found = ctx->l_tbl[k].leader; break; }
                }
            }
            if (found >= 0 && found != in->dst
                && ctx->def_cnt[found] == 1
                && opt_val_width(ctx->fn, found) == opt_val_width(ctx->fn, in->dst)) {
                in->op = IR_COPY;
                in->a = found;
                in->b = -1;
                in->imm = 0;
                in->is_float = 1;
                gvn_set_vn(ctx, in->dst, found);
                ctx->changed = 1;
            } else if (found < 0) {
                if (ctx->g_len < 512)
                    gvn_push(&ctx->g_tbl, &ctx->g_len, &ctx->g_cap, e);
                else if (ctx->l_len < 256)
                    gvn_push(&ctx->l_tbl, &ctx->l_len, &ctx->l_cap, e);
            }
            continue;
        }
        if (!gvn_op_pure(in->op) || in->dst < 0 || in->dst >= nv) continue;
        if (ctx->def_cnt[in->dst] != 1) continue;
        if (opt_val_is_ld(ctx->fn, in->dst) || opt_val_float(ctx->fn, in->dst) > 1)
            continue;
        /* GADDR/FADDR: CSE by symbol when a prior leader dominates this
         * block (gcc ivsr reuses &buf across loops).  Sticky table alone is
         * unsafe — sibling blocks must not share leaders. */
        if ((in->op == IR_GADDR || in->op == IR_FADDR) && in->call_name) {
            IRValue found = -1;
            for (size_t k = 0; k < ctx->sym_len; k++) {
                if (ctx->sym_tbl[k].op == in->op && ctx->sym_tbl[k].sym
                    && strcmp(ctx->sym_tbl[k].sym, in->call_name) == 0
                    && ctx->sym_tbl[k].blk >= 0
                    && domtree_dominates(ctx->dt, ctx->sym_tbl[k].blk, b)
                    && ctx->def_cnt[ctx->sym_tbl[k].leader] == 1
                    && opt_val_width(ctx->fn, ctx->sym_tbl[k].leader)
                       == opt_val_width(ctx->fn, in->dst)) {
                    found = ctx->sym_tbl[k].leader;
                    break;
                }
            }
            if (found >= 0 && found != in->dst) {
                IRValue dead = in->dst;
                for (size_t ui = 0; ui < ctx->fn->insts.len; ui++) {
                    IRInst *u = &ctx->fn->insts.data[ui];
                    if (u == in) continue;
                    if (u->a == dead) u->a = found;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == dead)
                        u->b = found;
                    if ((u->op == IR_SELECT || u->op == IR_RETURN)
                        && u->c == dead)
                        u->c = found;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        if (u->op == IR_CALL && u->call_callee == dead)
                            u->call_callee = found;
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == dead)
                                u->call_args[k] = found;
                    }
                }
                if (in->call_name) { free(in->call_name); in->call_name = NULL; }
                in->op = IR_COPY;
                in->a = found;
                in->b = -1;
                in->imm = 0;
                gvn_set_vn(ctx, dead, found);
                ctx->changed = 1;
            } else {
                GvnEntry e;
                memset(&e, 0, sizeof(e));
                e.op = in->op;
                e.width = in->width;
                e.sym = in->call_name;
                e.leader = in->dst;
                e.a_key = -1;
                e.b_key = -1;
                e.blk = b;
                gvn_push(&ctx->sym_tbl, &ctx->sym_len, &ctx->sym_cap, e);
            }
            continue;
        }
        int local_only = 0;

        IRValue ra = (in->a >= 0 && in->a < nv && ctx->vn[in->a] >= 0) ? ctx->vn[in->a] : in->a;
        IRValue rb = (in->b >= 0 && in->b < nv && ctx->vn[in->b] >= 0) ? ctx->vn[in->b] : in->b;

        GvnEntry e;
        memset(&e, 0, sizeof(e));
        e.op = in->op;
        e.width = in->width;
        e.is_unsigned = in->is_unsigned;
        if (!in->is_float) {
            switch (in->op) {
            case IR_ADD: case IR_SUB: case IR_MUL: case IR_SHL:
            case IR_BAND: case IR_BOR: case IR_BXOR:
            case IR_EQ:  case IR_NE:
                e.is_unsigned = 0;
                break;
            default: break;
            }
        }
        e.is_float = in->is_float;
        e.imm = (in->op == IR_SEXT || in->op == IR_ZEXT || in->op == IR_FCMP) ? in->imm : 0;
        e.sym = (in->op == IR_GADDR || in->op == IR_FADDR) ? in->call_name : NULL;
        e.orig_a = ra;
        e.orig_b = rb;
        e.leader = in->dst;

        int a_ssa = 1, b_ssa = 1;
        if (ra >= 0 && ra < nv) {
            if (ctx->is_const[ra]) {
                e.a_is_const = 1;
                e.a_key = ctx->cval[ra];
            } else {
                e.a_is_const = 0;
                e.a_key = ra;
                if (ctx->def_cnt[ra] != 1) a_ssa = 0;
            }
        } else {
            e.a_key = -1;
        }
        if (rb >= 0 && rb < nv) {
            if (ctx->is_const[rb]) {
                e.b_is_const = 1;
                e.b_key = ctx->cval[rb];
            } else {
                e.b_is_const = 0;
                e.b_key = rb;
                if (ctx->def_cnt[rb] != 1) b_ssa = 0;
            }
        } else {
            e.b_key = -1;
        }

        if (gvn_op_comm(in->op)) {
            int swap = 0;
            if (e.a_is_const > e.b_is_const) swap = 1;
            else if (e.a_is_const == e.b_is_const && e.a_key > e.b_key) swap = 1;
            if (swap) {
                int tc = e.a_is_const; e.a_is_const = e.b_is_const; e.b_is_const = tc;
                int64_t tk = e.a_key; e.a_key = e.b_key; e.b_key = tk;
            }
        }

        /* Look up in global table (dominating blocks), then local table. */
        IRValue found = -1;
        int found_local = 0;
        if (a_ssa && b_ssa && !local_only) {
            for (size_t k = 0; k < ctx->g_len; k++) {
                if (gvn_entry_eq(&ctx->g_tbl[k], &e)) {
                    found = ctx->g_tbl[k].leader;
                    break;
                }
            }
        }
        if (found < 0) {
            for (size_t k = 0; k < ctx->l_len; k++) {
                if (gvn_entry_eq(&ctx->l_tbl[k], &e)) {
                    found = ctx->l_tbl[k].leader;
                    found_local = 1;
                    break;
                }
            }
        }

        if (found >= 0 && found != in->dst
            && opt_val_float(ctx->fn, found) == opt_val_float(ctx->fn, in->dst)
            && opt_val_width(ctx->fn, found) == opt_val_width(ctx->fn, in->dst)) {
            if (in->call_name) { free(in->call_name); in->call_name = NULL; }
            in->op = IR_COPY;
            in->a = found;
            in->b = -1;
            in->imm = 0;
            if (ctx->def_cnt[found] == 1)
                gvn_set_vn(ctx, in->dst, found);
            (void)found_local;
            ctx->changed = 1;
        } else {
            if (a_ssa && b_ssa && !local_only && ctx->g_len < 512)
                gvn_push(&ctx->g_tbl, &ctx->g_len, &ctx->g_cap, e);
            else if (ctx->l_len < 256)
                gvn_push(&ctx->l_tbl, &ctx->l_len, &ctx->l_cap, e);
        }
    }

    size_t parent_l_len = ctx->l_len;
    int need_snap = 0;
    if (parent_l_len > 0) {
        for (size_t child = 0; child < ctx->dt->n; child++) {
            if ((int)child != b && ctx->dt->idom[child] == b
                && ctx->cfg->blocks[child].num_preds == 1) {
                need_snap = 1;
                break;
            }
        }
    }
    GvnEntry *parent_l_snap = NULL;
    if (need_snap) {
        parent_l_snap = xmalloc(parent_l_len * sizeof(GvnEntry));
        memcpy(parent_l_snap, ctx->l_tbl, parent_l_len * sizeof(GvnEntry));
    }
    for (size_t child = 0; child < ctx->dt->n; child++) {
        if ((int)child != b && ctx->dt->idom[child] == b) {
            if (ctx->cfg->blocks[child].num_preds == 1 && parent_l_len > 0) {
                if (ctx->l_cap < parent_l_len) {
                    ctx->l_cap = parent_l_len;
                    ctx->l_tbl = xrealloc(ctx->l_tbl, ctx->l_cap * sizeof(GvnEntry));
                }
                memcpy(ctx->l_tbl, parent_l_snap, parent_l_len * sizeof(GvnEntry));
                ctx->l_len = parent_l_len;
            } else {
                ctx->l_len = 0;
            }
            gvn_dfs(ctx, (int)child);
        }
    }
    free(parent_l_snap);

    while (ctx->vn_undo_len > saved_vn) {
        int v = ctx->vn_undo[--ctx->vn_undo_len];
        ctx->vn[v] = -1;
    }
    ctx->g_len = saved_g;
}

static int opt_gvn(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, NULL, is_const, cval);

    GvnCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fn = fn;
    ctx.cfg = &cfg;
    ctx.dt = &dt;
    ctx.def_cnt = def_cnt;
    ctx.is_const = is_const;
    ctx.cval = cval;
    ctx.vn = xmalloc((size_t)nv * sizeof(IRValue));
    for (int v = 0; v < nv; v++) ctx.vn[v] = -1;

    gvn_dfs(&ctx, cfg.entry);

    free(ctx.vn);
    free(ctx.vn_undo);
    free(ctx.g_tbl);
    free(ctx.l_tbl);
    free(ctx.sym_tbl);
    free(def_cnt);
    free(is_const);
    free(cval);
    domtree_free(&dt);
    cfg_free(&cfg);
    return ctx.changed;
}

/* ================================================================== */
/* opt_licm — Loop-Invariant Code Motion                              */
/* ================================================================== */

static int licm_op_hoistable(IROpcode op) {
    switch (op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_ROL:
    case IR_NEG: case IR_BNOT:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_FADD: case IR_FSUB: case IR_FMUL:
    case IR_SITOFP: case IR_FPEXT: case IR_FPTRUNC:
        return 1;
    default:
        return 0;
    }
}

typedef struct NatLoop {
    int header;
    char *blocks;
    int size;
} NatLoop;

typedef struct MemKey {
    int obj_kind;     /* 0 = arbitrary base SSA, 1 = GADDR, 2 = ALLOCA */
    IRValue base_v;   /* base SSA or alloca id (unused for kind 1) */
    const char *gname;/* global name for kind 1 */
    IRValue idx_v;    /* optional index SSA (-1 if none) */
    int64_t idx_scale;/* byte scale of idx_v */
    int64_t off;      /* constant byte offset */
} MemKey;
static void mem_decompose_ptr(const IRFunction *fn, const int *udef,
                              const char *is_const, const int64_t *cval,
                              IRValue ptr, MemKey *out);
static int mem_alias(const IRModule *ir, const MemKey *a, int wa,
                     const MemKey *b, int wb);

static int opt_licm(IRModule *ir, IRFunction *fn) {
    if (fn->next_value_id <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn))
        return 0;

    int total_changed = 0;

    /* Up to 16 passes so hoisting out of inner loops feeds outer loops. */
    for (int pass = 0; pass < 16; pass++) {
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 2) { cfg_free(&cfg); break; }

        DomTree dt;
        domtree_build_idom(&dt, &cfg);

        /* Collect natural loops grouped by header. */
        NatLoop *loops = NULL;
        int nloops = 0;
        int *hdr_to_loop = xmalloc(nb * sizeof(int));
        for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
        int *stk = xmalloc(nb * sizeof(int));

        for (size_t bi = 0; bi < nb; bi++) {
            const CFGBlock *b = &cfg.blocks[bi];
            for (size_t si = 0; si < b->num_succs; si++) {
                int h = b->succs[si];
                if (h < 0 || (size_t)h >= nb) continue;
                if (!domtree_dominates(&dt, h, (int)bi)) continue;
                int li = hdr_to_loop[h];
                if (li < 0) {
                    loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                    li = nloops++;
                    loops[li].header = h;
                    loops[li].blocks = xmalloc(nb);
                    memset(loops[li].blocks, 0, nb);
                    loops[li].blocks[h] = 1;
                    loops[li].size = 1;
                    hdr_to_loop[h] = li;
                }
                size_t sp = 0;
                if (!loops[li].blocks[bi]) {
                    loops[li].blocks[bi] = 1;
                    loops[li].size++;
                    stk[sp++] = (int)bi;
                }
                while (sp > 0) {
                    int cur = stk[--sp];
                    const CFGBlock *cb = &cfg.blocks[cur];
                    for (size_t pi = 0; pi < cb->num_preds; pi++) {
                        int p = cb->preds[pi];
                        if (p >= 0 && (size_t)p < nb && !loops[li].blocks[p]) {
                            loops[li].blocks[p] = 1;
                            loops[li].size++;
                            stk[sp++] = p;
                        }
                    }
                }
            }
        }
        free(stk);
        free(hdr_to_loop);

        if (nloops == 0) {
            free(loops);
            domtree_free(&dt);
            cfg_free(&cfg);
            break;
        }

        /* Sort loops innermost-first (smallest block count first). */
        for (int a = 0; a < nloops; a++) {
            for (int b = a + 1; b < nloops; b++) {
                if (loops[b].size < loops[a].size) {
                    NatLoop tmp = loops[a];
                    loops[a] = loops[b];
                    loops[b] = tmp;
                }
            }
        }

        int nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef_l = xmalloc((size_t)nv * sizeof(int));
        char *is_const_l = xmalloc((size_t)nv);
        int64_t *cval_l = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef_l, is_const_l, cval_l);

        int pass_changed = 0;
        for (int li = 0; li < nloops; li++) {
            int h = loops[li].header;
            const char *in_loop = loops[li].blocks;

            /* Require a unique outside predecessor `pre` that only enters `h`. */
            int pre = -1, n_out_preds = 0;
            for (size_t pi = 0; pi < cfg.blocks[h].num_preds; pi++) {
                int p = cfg.blocks[h].preds[pi];
                if (p >= 0 && (size_t)p < nb && !in_loop[p]) {
                    pre = p;
                    n_out_preds++;
                }
            }
            if (n_out_preds != 1 || pre < 0) continue;
            if (cfg.blocks[pre].num_succs != 1) continue;
            if (!domtree_dominates(&dt, pre, h)) continue;

            /* Collect all values defined anywhere inside this loop. */
            char *def_in_loop = xmalloc((size_t)nv);
            memset(def_in_loop, 0, (size_t)nv);
            for (size_t bi = 0; bi < nb; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op))
                        def_in_loop[in->dst] = 1;
                    if (in->op == IR_CALL) {
                        if (in->b >= 0 && in->b < nv) def_in_loop[in->b] = 1;
                        if (in->c >= 0 && in->c < nv) def_in_loop[in->c] = 1;
                        if (in->d >= 0 && in->d < nv) def_in_loop[in->d] = 1;
                    } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv) {
                        def_in_loop[in->c] = 1;
                    }
                }
            }

            /* Mark loop-invariant single-def instructions (fixed point).
             * 1 = invariant CONST/GADDR/FADDR (only hoist if needed by a 2)
             * 2 = invariant real computation (hoist!) */
            char *inv_val = xmalloc((size_t)nv);
            char *hoist_inst = xmalloc(fn->insts.len);
            memset(inv_val, 0, (size_t)nv);
            memset(hoist_inst, 0, fn->insts.len);

            int n_real = 0;
            for (int iter = 0; iter < 16; iter++) {
                int ch = 0;
                for (size_t bi = 0; bi < nb; bi++) {
                    if (!in_loop[bi]) continue;
                    for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                        if (hoist_inst[ii]) continue;
                        const IRInst *in = &fn->insts.data[ii];
                        if (in->dst < 0 || in->dst >= nv || def_cnt[in->dst] != 1)
                            continue;
                        if (opt_val_is_ld(fn, in->dst) || opt_val_float(fn, in->dst) > 1)
                            continue;
                        if (in->op == IR_GADDR || in->op == IR_FADDR) {
                            /* Always hoist &global out of the loop so a
                             * later loop can CSE it (gcc ivsr &buf). */
                            if (n_real < 20) {
                                hoist_inst[ii] = 2;
                                inv_val[in->dst] = 2;
                                n_real++;
                                ch = 1;
                            }
                            continue;
                        }
                        if (in->op == IR_CONST) {
                            hoist_inst[ii] = 1;
                            inv_val[in->dst] = 1;
                            ch = 1;
                            continue;
                        }
                        int hoist_ok = licm_op_hoistable(in->op);
                        if (!hoist_ok && (in->op == IR_DIV || in->op == IR_MOD)
                            && !in->is_float && in->b >= 0 && in->b < nv
                            && is_const_l[in->b]
                            && (cval_l[in->b] >= 2 || cval_l[in->b] <= -2))
                            hoist_ok = 1;
                        if (!hoist_ok) continue;
                        if (n_real >= 20) continue;
                        int a_ok = (in->a < 0) || (in->a < nv && (!def_in_loop[in->a] || inv_val[in->a]));
                        int b_ok = (in->b < 0) || (in->b < nv && (!def_in_loop[in->b] || inv_val[in->b]));
                        if (a_ok && b_ok) {
                            hoist_inst[ii] = 2;
                            inv_val[in->dst] = 2;
                            n_real++;
                            ch = 1;
                        }
                    }
                }
                if (!ch) break;
            }

            if (n_real > 0) {
                /* Keep only CONST/GADDR/FADDR entries that are actually used
                 * by a hoisted real computation (status == 2). */
                char *need_dep = xmalloc((size_t)nv);
                memset(need_dep, 0, (size_t)nv);
                for (size_t ii = 0; ii < fn->insts.len; ii++) {
                    if (hoist_inst[ii] != 2) continue;
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->a >= 0 && in->a < nv && inv_val[in->a] == 1)
                        need_dep[in->a] = 1;
                    if (in->b >= 0 && in->b < nv && inv_val[in->b] == 1)
                        need_dep[in->b] = 1;
                }
                for (size_t ii = 0; ii < fn->insts.len; ii++) {
                    if (hoist_inst[ii] == 1) {
                        IRValue d = fn->insts.data[ii].dst;
                        if (d < 0 || d >= nv || !need_dep[d])
                            hoist_inst[ii] = 0;
                    }
                }
                free(need_dep);

                /* Find insertion point in `pre`: before terminator AND before
                 * trailing phi-resolution COPYs whose dst is modified in loop. */
                size_t ins_pos = cfg.blocks[pre].end;
                if (ins_pos > cfg.blocks[pre].start) {
                    IROpcode lop = fn->insts.data[ins_pos - 1].op;
                    if (lop == IR_BR || lop == IR_CBR || lop == IR_BR_TABLE
                        || lop == IR_JMP_PTR || lop == IR_RETURN)
                        ins_pos--;
                }
                while (ins_pos > cfg.blocks[pre].start) {
                    const IRInst *prev = &fn->insts.data[ins_pos - 1];
                    if (prev->op == IR_COPY && prev->dst >= 0 && prev->dst < nv
                        && def_in_loop[prev->dst])
                        ins_pos--;
                    else
                        break;
                }

                /* Rebuild instruction array with hoisted instructions moved
                 * to `ins_pos` in original order. */
                IRInstArray out;
                out.data = xmalloc(fn->insts.len * sizeof(IRInst));
                out.len = 0;
                out.cap = fn->insts.len;
                for (size_t ii = 0; ii < ins_pos; ii++) {
                    if (!hoist_inst[ii])
                        opt_push_inst_p(&out, &fn->insts.data[ii]);
                }
                for (size_t ii = 0; ii < fn->insts.len; ii++) {
                    if (hoist_inst[ii])
                        opt_push_inst_p(&out, &fn->insts.data[ii]);
                }
                for (size_t ii = ins_pos; ii < fn->insts.len; ii++) {
                    if (!hoist_inst[ii])
                        opt_push_inst_p(&out, &fn->insts.data[ii]);
                }
                free(fn->insts.data);
                fn->insts = out;
                pass_changed = 1;
                total_changed = 1;
            }

            /* Hoist loads of a fixed alloca/global slot when the loop
             * never stores over that slot.  A va_list walk reloads the
             * reg_save pointer every step even though only gp_offset is
             * written; that pointer is invariant. */
            if (!pass_changed) {
                int loop_bad = 0;
                for (size_t bi = 0; bi < nb && !loop_bad; bi++) {
                    if (!in_loop[bi]) continue;
                    for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                        const IRInst *in = &fn->insts.data[ii];
                        if (in->op == IR_CALL || in->op == IR_ASM || in->is_volatile
                            || in->op == IR_RETURN || opt_op_vec_store(in->op))
                            loop_bad = 1;
                    }
                }
                if (!loop_bad) {
                    size_t ins_pos = cfg.blocks[pre].end;
                    if (ins_pos > cfg.blocks[pre].start) {
                        IROpcode lop = fn->insts.data[ins_pos - 1].op;
                        if (lop == IR_BR || lop == IR_CBR || lop == IR_BR_TABLE
                            || lop == IR_JMP_PTR || lop == IR_RETURN)
                            ins_pos--;
                    }
                    char *move_ld = xmalloc(fn->insts.len);
                    int *copy_from = xmalloc(fn->insts.len * sizeof(int));
                    memset(move_ld, 0, fn->insts.len);
                    for (size_t ii = 0; ii < fn->insts.len; ii++) copy_from[ii] = -1;
                    int nmove = 0;
                    for (size_t bi = 0; bi < nb && nmove < 8; bi++) {
                        if (!in_loop[bi]) continue;
                        for (size_t ii = cfg.blocks[bi].start;
                             ii < cfg.blocks[bi].end && nmove < 8; ii++) {
                            const IRInst *in = &fn->insts.data[ii];
                            if (in->op != IR_LOAD_PTR || in->dst < 0 || in->dst >= nv
                                || def_cnt[in->dst] != 1)
                                continue;
                            int w = in->width;
                            if (w != 1 && w != 2 && w != 4 && w != 8) continue;
                            if (opt_val_is_ld(fn, in->dst) || opt_val_float(fn, in->dst) > 1)
                                continue;
                            if (in->a < 0 || in->a >= nv) continue;
                            /* The address may be an invariant add inside the
                             * loop (`alloca + field`).  Every SSA it uses must
                             * be a constant, an addr/copy/add of those, or a
                             * value defined in a block that dominates the
                             * preheader. */
                            {
                                IRValue astk[12];
                                int asp = 0, aok = 1;
                                astk[asp++] = in->a;
                                while (asp > 0 && aok) {
                                    IRValue cur = astk[--asp];
                                    if (cur < 0 || cur >= nv) { aok = 0; break; }
                                    if (!def_in_loop[cur]) {
                                        int di = udef_l[cur];
                                        int db = -1;
                                        if (di < 0) { aok = 0; break; }
                                        for (size_t ab = 0; ab < nb; ab++) {
                                            if (di >= (int)cfg.blocks[ab].start
                                                && di < (int)cfg.blocks[ab].end) {
                                                db = (int)ab;
                                                break;
                                            }
                                        }
                                        if (db < 0 || !domtree_dominates(&dt, db, pre))
                                            aok = 0;
                                        continue;
                                    }
                                    if (def_cnt[cur] != 1 || udef_l[cur] < 0) {
                                        aok = 0;
                                        break;
                                    }
                                    const IRInst *ad = &fn->insts.data[udef_l[cur]];
                                    if (ad->op == IR_CONST || ad->op == IR_GADDR
                                        || ad->op == IR_GADDR_TLS)
                                        continue;
                                    if (ad->op == IR_ADDR || ad->op == IR_COPY) {
                                        if (asp < 12) astk[asp++] = ad->a;
                                        else aok = 0;
                                    } else if (ad->op == IR_ADD && !ad->is_float) {
                                        if (asp < 11) {
                                            astk[asp++] = ad->a;
                                            astk[asp++] = ad->b;
                                        } else aok = 0;
                                    } else {
                                        aok = 0;
                                    }
                                }
                                if (!aok) continue;
                            }
                            MemKey lk;
                            mem_decompose_ptr(fn, udef_l, is_const_l, cval_l, in->a, &lk);
                            /* Fixed alloca slot, or a scalar global.  Indexed
                             * addresses change every trip. */
                            if (lk.idx_v >= 0)
                                continue;
                            if (lk.obj_kind != 2 && lk.obj_kind != 1)
                                continue;
                            int aliased = 0;
                            for (size_t sb = 0; sb < nb && !aliased; sb++) {
                                if (!in_loop[sb]) continue;
                                for (size_t si = cfg.blocks[sb].start;
                                     si < cfg.blocks[sb].end; si++) {
                                    const IRInst *st = &fn->insts.data[si];
                                    if (st->op != IR_STORE_PTR && st->op != IR_STORE)
                                        continue;
                                    int sw = st->width;
                                    if (sw != 1 && sw != 2 && sw != 4 && sw != 8
                                        && !(sw == 16 && opt_val_is_ld(fn, st->b))) {
                                        aliased = 1;
                                        break;
                                    }
                                    MemKey sk;
                                    if (st->op == IR_STORE) {
                                        memset(&sk, 0, sizeof(sk));
                                        sk.obj_kind = 2;
                                        sk.base_v = st->a;
                                        sk.idx_v = -1;
                                    } else {
                                        mem_decompose_ptr(fn, udef_l, is_const_l, cval_l,
                                                          st->a, &sk);
                                    }
                                    if (mem_alias(ir, &lk, w, &sk, sw) != 0) {
                                        aliased = 1;
                                        break;
                                    }
                                }
                            }
                            if (aliased) continue;
                            int dup = -1;
                            for (size_t pj = 0; pj < fn->insts.len; pj++) {
                                if (!move_ld[pj]) continue;
                                const IRInst *p = &fn->insts.data[pj];
                                /* Only a previously hoisted LOAD_PTR is a
                                 * value CSE candidate.  Address arithmetic
                                 * marked in move_ld (ADDR/ADD of the same
                                 * alloca) would otherwise match a later
                                 * field load's MemKey and replace that load
                                 * with a COPY of the address. */
                                if (p->op != IR_LOAD_PTR) continue;
                                if (p->width != w || p->is_unsigned != in->is_unsigned)
                                    continue;
                                MemKey pk;
                                mem_decompose_ptr(fn, udef_l, is_const_l, cval_l, p->a, &pk);
                                if (pk.off == lk.off && pk.obj_kind == lk.obj_kind
                                    && ((lk.obj_kind == 2 && pk.base_v == lk.base_v)
                                        || (lk.obj_kind == 1 && pk.gname && lk.gname
                                            && strcmp(pk.gname, lk.gname) == 0))) {
                                    dup = (int)p->dst;
                                    break;
                                }
                            }
                            if ((int)ii < (int)ins_pos) continue;
                            if (dup >= 0) {
                                copy_from[ii] = dup;
                            } else {
                                IRValue astk2[12];
                                int asp2 = 0, place_ok = 1;
                                astk2[asp2++] = in->a;
                                while (asp2 > 0 && place_ok) {
                                    IRValue cur = astk2[--asp2];
                                    if (cur < 0 || cur >= nv || !def_in_loop[cur]) continue;
                                    int di = udef_l[cur];
                                    if (di < 0 || di < (int)ins_pos) {
                                        place_ok = 0;
                                        break;
                                    }
                                    const IRInst *ad = &fn->insts.data[di];
                                    if (ad->op == IR_ADDR || ad->op == IR_COPY) {
                                        if (asp2 < 12) astk2[asp2++] = ad->a;
                                    } else if (ad->op == IR_ADD && !ad->is_float) {
                                        if (asp2 < 11) {
                                            astk2[asp2++] = ad->a;
                                            astk2[asp2++] = ad->b;
                                        }
                                    }
                                }
                                if (!place_ok) continue;
                                astk2[0] = in->a;
                                asp2 = 1;
                                while (asp2 > 0) {
                                    IRValue cur = astk2[--asp2];
                                    if (cur < 0 || cur >= nv || !def_in_loop[cur]) continue;
                                    int di = udef_l[cur];
                                    if (di < 0) continue;
                                    move_ld[di] = 1;
                                    const IRInst *ad = &fn->insts.data[di];
                                    if (ad->op == IR_ADDR || ad->op == IR_COPY) {
                                        if (asp2 < 12) astk2[asp2++] = ad->a;
                                    } else if (ad->op == IR_ADD && !ad->is_float) {
                                        if (asp2 < 11) {
                                            astk2[asp2++] = ad->a;
                                            astk2[asp2++] = ad->b;
                                        }
                                    }
                                }
                                move_ld[ii] = 1;
                                nmove++;
                            }
                        }
                    }
                    if (nmove > 0) {
                        IRInstArray out;
                        out.data = xmalloc((fn->insts.len) * sizeof(IRInst));
                        out.len = 0;
                        out.cap = fn->insts.len;
                        for (size_t ii = 0; ii < ins_pos; ii++) {
                            if (!move_ld[ii])
                                opt_push_inst_p(&out, &fn->insts.data[ii]);
                        }
                        for (size_t ii = 0; ii < fn->insts.len; ii++) {
                            if (move_ld[ii])
                                opt_push_inst_p(&out, &fn->insts.data[ii]);
                        }
                        for (size_t ii = ins_pos; ii < fn->insts.len; ii++) {
                            if (move_ld[ii]) continue;
                            if (copy_from[ii] >= 0) {
                                IRInst cp = fn->insts.data[ii];
                                cp.op = IR_COPY;
                                cp.a = copy_from[ii];
                                cp.b = -1;
                                cp.imm = 0;
                                opt_push_inst_p(&out, &cp);
                            } else {
                                opt_push_inst_p(&out, &fn->insts.data[ii]);
                            }
                        }
                        free(fn->insts.data);
                        fn->insts = out;
                        pass_changed = 1;
                        total_changed = 1;
                    }
                    free(move_ld);
                    free(copy_from);
                }
            }

            free(def_in_loop);
            free(inv_val);
            free(hoist_inst);
            if (pass_changed) break; /* CFG offsets shifted; rebuild next pass */
        }

        free(def_cnt);
        free(udef_l);
        free(is_const_l);
        free(cval_l);
        for (int li = 0; li < nloops; li++) free(loops[li].blocks);
        free(loops);
        domtree_free(&dt);
        cfg_free(&cfg);
        if (!pass_changed) break;
    }

    return total_changed;
}

/* ================================================================== */
/* opt_dist_gep — Distribute signed array-index additions             */
/*                                                                     */
/* Rewrites pointer arithmetic of the form                             */
/*   base + sext(x +/- c) * scale  ->  (base + sext(x) * scale) +/- c*scale */
/* and, inside a loop with invariant base + invariant x:               */
/*   base + sext(inv + var) * scale -> (base + sext(inv)*scale) + sext(var)*scale */
/* so GVN merges sibling accesses (a[i], a[i+1], a[i-1]) and LICM      */
/* hoists invariant row pointers (C[i*N + j] -> row_C[j]).             */
/* ================================================================== */

static int dist_gep_val_safe(const IRFunction *fn, const int *def_cnt,
                             IRValue v, size_t from_i, size_t to_i) {
    if (v < 0 || v >= fn->next_value_id) return 0;
    if (def_cnt[v] == 1) return 1;
    if (from_i >= to_i) return 0;
    for (size_t k = from_i + 1; k < to_i; k++) {
        const IRInst *in = &fn->insts.data[k];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
            || in->op == IR_BR_TABLE || in->op == IR_JMP_PTR)
            return 0;
        if (in->dst == v && !opt_op_vec_store(in->op)) return 0;
        if (in->op == IR_CALL && (in->b == v || in->c == v || in->d == v)) return 0;
        if (ir_op_with_overflow(in->op) && in->c == v) return 0;
    }
    return 1;
}

static int opt_dist_gep(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;
    int has_sext48 = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_SEXT && in->imm == 4 && in->width == 8) {
            has_sext48 = 1;
            break;
        }
    }
    if (!has_sext48) return 0;

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    /* Mark SSA values used as pointers (LOAD_PTR/STORE_PTR or derived ADD). */
    char *is_ptr_use = xmalloc((size_t)nv);
    memset(is_ptr_use, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if ((in->op == IR_LOAD_PTR || in->op == IR_STORE_PTR)
            && in->a >= 0 && in->a < nv)
            is_ptr_use[in->a] = 1;
    }
    for (int p = 0; p < 3; p++) {
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_ADD && !in->is_float && in->width == 8
                && in->dst >= 0 && in->dst < nv && is_ptr_use[in->dst]) {
                if (in->a >= 0 && in->a < nv && opt_val_width(fn, in->a) == 8)
                    is_ptr_use[in->a] = 1;
                if (in->b >= 0 && in->b < nv && opt_val_width(fn, in->b) == 8)
                    is_ptr_use[in->b] = 1;
            }
        }
    }

    /* Identify innermost loop membership & per-loop defs for Case 2. */
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    size_t nb = cfg.num;
    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    memset(inst_blk, 0, fn->insts.len * sizeof(int));
    for (size_t bi = 0; bi < nb; bi++)
        for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++)
            inst_blk[ii] = (int)bi;

    /* For each block, find its smallest enclosing natural loop's def set. */
    NatLoop *loops = NULL;
    int nloops = 0;
    int *hdr_to_loop = xmalloc((nb ? nb : 1) * sizeof(int));
    for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
    int *stk = xmalloc((nb ? nb : 1) * sizeof(int));
    for (size_t bi = 0; bi < nb; bi++) {
        const CFGBlock *b = &cfg.blocks[bi];
        for (size_t si = 0; si < b->num_succs; si++) {
            int h = b->succs[si];
            if (h < 0 || (size_t)h >= nb || !domtree_dominates(&dt, h, (int)bi)) continue;
            int li = hdr_to_loop[h];
            if (li < 0) {
                loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                li = nloops++;
                loops[li].header = h;
                loops[li].blocks = xmalloc(nb);
                memset(loops[li].blocks, 0, nb);
                loops[li].blocks[h] = 1;
                loops[li].size = 1;
                hdr_to_loop[h] = li;
            }
            size_t sp = 0;
            if (!loops[li].blocks[bi]) {
                loops[li].blocks[bi] = 1;
                loops[li].size++;
                stk[sp++] = (int)bi;
            }
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int pr = cfg.blocks[cur].preds[pi];
                    if (pr >= 0 && (size_t)pr < nb && !loops[li].blocks[pr]) {
                        loops[li].blocks[pr] = 1;
                        loops[li].size++;
                        stk[sp++] = pr;
                    }
                }
            }
        }
    }
    free(stk);
    free(hdr_to_loop);

    int *blk_inner_loop = xmalloc((nb ? nb : 1) * sizeof(int));
    for (size_t bi = 0; bi < nb; bi++) {
        int best = -1, best_sz = 0x7fffffff;
        for (int li = 0; li < nloops; li++) {
            if (loops[li].blocks[bi] && loops[li].size < best_sz) {
                best = li;
                best_sz = loops[li].size;
            }
        }
        blk_inner_loop[bi] = best;
    }

    char **loop_defs = NULL;
    if (nloops > 0) {
        loop_defs = xmalloc((size_t)nloops * sizeof(char *));
        for (int li = 0; li < nloops; li++) {
            loop_defs[li] = xmalloc((size_t)nv);
            memset(loop_defs[li], 0, (size_t)nv);
            for (size_t bi = 0; bi < nb; bi++) {
                if (!loops[li].blocks[bi]) continue;
                for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op))
                        loop_defs[li][in->dst] = 1;
                    if (in->op == IR_CALL) {
                        if (in->b >= 0 && in->b < nv) loop_defs[li][in->b] = 1;
                        if (in->c >= 0 && in->c < nv) loop_defs[li][in->c] = 1;
                        if (in->d >= 0 && in->d < nv) loop_defs[li][in->d] = 1;
                    } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv) {
                        loop_defs[li][in->c] = 1;
                    }
                }
            }
        }
    }

    IRInstArray out;
    out.data = NULL;
    out.len = 0;
    out.cap = 0;
    int changed = 0;

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inp = &fn->insts.data[i];
        int rewrote = 0;
        if (inp->op == IR_ADD && !inp->is_float && inp->width == 8
            && inp->dst >= 0 && inp->dst < nv && is_ptr_use[inp->dst]
            && inp->a >= 0 && inp->a < nv && inp->b >= 0 && inp->b < nv) {
            IRInst in = *inp;
            IRValue sides[2] = { in.a, in.b };
            for (int sd = 0; sd < 2 && !rewrote; sd++) {
                IRValue base = sides[sd];
                IRValue idx_op = sides[1 - sd];
                if (idx_op < 0 || idx_op >= nv || udef[idx_op] < 0) continue;
                /* Peel optional MUL/SHL scale. */
                IROpcode scale_op = IR_COPY;
                int64_t scale_val = 1;
                int64_t sh_amt = 0;
                IRValue ext_v = idx_op;
                const IRInst *mi = &fn->insts.data[udef[idx_op]];
                if (mi->op == IR_MUL && !mi->is_float && mi->width == 8) {
                    if (mi->b >= 0 && mi->b < nv && is_const[mi->b]
                        && cval[mi->b] > 0 && cval[mi->b] <= 65536) {
                        scale_op = IR_MUL; scale_val = cval[mi->b]; ext_v = mi->a;
                    } else if (mi->a >= 0 && mi->a < nv && is_const[mi->a]
                               && cval[mi->a] > 0 && cval[mi->a] <= 65536) {
                        scale_op = IR_MUL; scale_val = cval[mi->a]; ext_v = mi->b;
                    } else continue;
                } else if (mi->op == IR_SHL && !mi->is_float && mi->width == 8) {
                    if (mi->b >= 0 && mi->b < nv && is_const[mi->b]
                        && cval[mi->b] >= 1 && cval[mi->b] <= 16) {
                        scale_op = IR_SHL; sh_amt = cval[mi->b];
                        scale_val = (int64_t)1 << sh_amt; ext_v = mi->a;
                    } else continue;
                }
                if (ext_v < 0 || ext_v >= nv || udef[ext_v] < 0) continue;
                const IRInst *ei = &fn->insts.data[udef[ext_v]];
                if (ei->op != IR_SEXT || ei->imm != 4 || ei->width != 8) continue;
                IRValue sv = ei->a;
                if (sv < 0 || sv >= nv || udef[sv] < 0) continue;
                const IRInst *si = &fn->insts.data[udef[sv]];
                if ((si->op != IR_ADD && si->op != IR_SUB) || si->is_float
                    || si->is_unsigned || si->width != 4)
                    continue;
                size_t si_pos = (size_t)udef[sv];

                /* Case 1: signed (x +/- small_const). */
                int c_side = -1;
                if (si->b >= 0 && si->b < nv && is_const[si->b]
                    && cval[si->b] >= -1024 && cval[si->b] <= 1024 && cval[si->b] != 0)
                    c_side = 1;
                else if (si->op == IR_ADD && si->a >= 0 && si->a < nv && is_const[si->a]
                         && cval[si->a] >= -1024 && cval[si->a] <= 1024 && cval[si->a] != 0)
                    c_side = 0;
                if (c_side >= 0) {
                    IRValue xv = c_side ? si->a : si->b;
                    int64_t delta = c_side ? cval[si->b] : cval[si->a];
                    if (si->op == IR_SUB) delta = -delta;
                    int64_t scaled_delta = delta * scale_val;
                    if (scaled_delta < -0x7fffffffLL || scaled_delta > 0x7fffffffLL)
                        continue;
                    if (!dist_gep_val_safe(fn, def_cnt, xv, si_pos, i)) continue;
                    if (!changed) {
                        out.cap = fn->insts.len + 32;
                        out.data = xmalloc(out.cap * sizeof(IRInst));
                        opt_push_range(&out, fn->insts.data, i);
                    }

                    IRValue e1 = fn->next_value_id++;
                    opt_set_value_meta(fn, e1, 8, 0, 0);
                    opt_push_inst(&out, opt_make_inst(IR_SEXT, e1, xv, -1, 4, 8, 0, 0, in.loc));
                    IRValue m1 = e1;
                    if (scale_op == IR_MUL || scale_op == IR_SHL) {
                        IRValue cs = fn->next_value_id++;
                        m1 = fn->next_value_id++;
                        opt_set_value_meta(fn, cs, 8, 0, 0);
                        opt_set_value_meta(fn, m1, 8, 0, 0);
                        opt_push_inst(&out, opt_make_inst(IR_CONST, cs, -1, -1,
                                                          scale_op == IR_MUL ? scale_val : sh_amt,
                                                          8, 0, 0, in.loc));
                        opt_push_inst(&out, opt_make_inst(scale_op, m1, e1, cs, 0, 8, 0, 0, in.loc));
                    }
                    IRValue p1 = fn->next_value_id++;
                    IRValue coff = fn->next_value_id++;
                    opt_set_value_meta(fn, p1, 8, 1, 0);
                    opt_set_value_meta(fn, coff, 8, 0, 0);
                    opt_push_inst(&out, opt_make_inst(IR_ADD, p1, base, m1, 0, 8, 1, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_CONST, coff, -1, -1,
                                                      delta * scale_val, 8, 0, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_ADD, in.dst, p1, coff, 0, 8, 1, 0, in.loc));
                    rewrote = 1;
                    changed = 1;
                    break;
                }

                /* Case 2: inside loop L, base is inv (or GADDR), one of (a,b)
                 * is loop-invariant and the other is loop-variant! */
                int li = blk_inner_loop[inst_blk[i]];
                if (li >= 0 && si->op == IR_ADD && si->a >= 0 && si->a < nv
                    && si->b >= 0 && si->b < nv) {
                    const char *dl = loop_defs[li];
                    int base_inv = !dl[base]
                        || (udef[base] >= 0 && fn->insts.data[udef[base]].op == IR_GADDR);
                    int a_inv = !dl[si->a];
                    int b_inv = !dl[si->b];
                    if (base_inv && (a_inv != b_inv)) {
                        IRValue inv_v = a_inv ? si->a : si->b;
                        IRValue var_v = a_inv ? si->b : si->a;
                        if (!dist_gep_val_safe(fn, def_cnt, inv_v, si_pos, i)) continue;
                        if (!dist_gep_val_safe(fn, def_cnt, var_v, si_pos, i)) continue;
                        if (!changed) {
                            out.cap = fn->insts.len + 32;
                            out.data = xmalloc(out.cap * sizeof(IRInst));
                            opt_push_range(&out, fn->insts.data, i);
                        }

                        IRValue e_inv = fn->next_value_id++;
                        opt_set_value_meta(fn, e_inv, 8, 0, 0);
                        opt_push_inst(&out, opt_make_inst(IR_SEXT, e_inv, inv_v, -1, 4, 8, 0, 0, in.loc));
                        IRValue m_inv = e_inv;
                        if (scale_op == IR_MUL || scale_op == IR_SHL) {
                            IRValue cs = fn->next_value_id++;
                            m_inv = fn->next_value_id++;
                            opt_set_value_meta(fn, cs, 8, 0, 0);
                            opt_set_value_meta(fn, m_inv, 8, 0, 0);
                            opt_push_inst(&out, opt_make_inst(IR_CONST, cs, -1, -1,
                                                              scale_op == IR_MUL ? scale_val : sh_amt,
                                                              8, 0, 0, in.loc));
                            opt_push_inst(&out, opt_make_inst(scale_op, m_inv, e_inv, cs, 0, 8, 0, 0, in.loc));
                        }
                        IRValue row_base = fn->next_value_id++;
                        opt_set_value_meta(fn, row_base, 8, 1, 0);
                        opt_push_inst(&out, opt_make_inst(IR_ADD, row_base, base, m_inv, 0, 8, 1, 0, in.loc));

                        IRValue e_var = fn->next_value_id++;
                        opt_set_value_meta(fn, e_var, 8, 0, 0);
                        opt_push_inst(&out, opt_make_inst(IR_SEXT, e_var, var_v, -1, 4, 8, 0, 0, in.loc));
                        IRValue m_var = e_var;
                        if (scale_op == IR_MUL || scale_op == IR_SHL) {
                            IRValue cs2 = fn->next_value_id++;
                            m_var = fn->next_value_id++;
                            opt_set_value_meta(fn, cs2, 8, 0, 0);
                            opt_set_value_meta(fn, m_var, 8, 0, 0);
                            opt_push_inst(&out, opt_make_inst(IR_CONST, cs2, -1, -1,
                                                              scale_op == IR_MUL ? scale_val : sh_amt,
                                                              8, 0, 0, in.loc));
                            opt_push_inst(&out, opt_make_inst(scale_op, m_var, e_var, cs2, 0, 8, 0, 0, in.loc));
                        }
                        opt_push_inst(&out, opt_make_inst(IR_ADD, in.dst, row_base, m_var, 0, 8, 1, 0, in.loc));
                        rewrote = 1;
                        changed = 1;
                        break;
                    }
                }
            }
        }
        if (!rewrote && changed)
            opt_push_inst_p(&out, inp);
    }

    if (changed) {
        free(fn->insts.data);
        fn->insts = out;
    }

    for (int li = 0; li < nloops; li++) {
        free(loops[li].blocks);
        free(loop_defs[li]);
    }
    free(loops);
    free(loop_defs);
    free(blk_inner_loop);
    free(inst_blk);
    domtree_free(&dt);
    cfg_free(&cfg);
    free(is_ptr_use);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    return changed;
}

/* ================================================================== */
/* opt_local_mem — Local Load-Store Forwarding, RLE, and Local DSE    */
/* ================================================================== */

typedef struct MemSlot {
    MemKey key;
    int width;
    int is_float;
    int is_unsigned;
    IRValue val;
    int from_store;
    int was_read;
    int store_idx;
} MemSlot;

static int mem_peel_scaled_idx(const IRFunction *fn, const int *udef,
                               const char *is_const, const int64_t *cval,
                               IRValue v, IRValue *idx_out, int64_t *scale_out,
                               int64_t *disp_out) {
    int nv = fn->next_value_id;
    int64_t scale = 1;
    IRValue cur = v;
    if (cur >= 0 && cur < nv && udef[cur] >= 0) {
        const IRInst *d = &fn->insts.data[udef[cur]];
        if (d->op == IR_MUL && !d->is_float) {
            if (d->b >= 0 && d->b < nv && is_const[d->b] && cval[d->b] > 0) {
                scale = cval[d->b];
                cur = d->a;
            } else if (d->a >= 0 && d->a < nv && is_const[d->a] && cval[d->a] > 0) {
                scale = cval[d->a];
                cur = d->b;
            }
        } else if (d->op == IR_SHL && !d->is_float && d->b >= 0 && d->b < nv
                   && is_const[d->b] && cval[d->b] >= 0 && cval[d->b] <= 10) {
            scale = (int64_t)1 << cval[d->b];
            cur = d->a;
        }
    }
    /* Peel SEXT(signed_add(i, small_const)) so &a[i+1] and &a[i] share key. */
    int64_t disp = 0;
    if (cur >= 0 && cur < nv && udef[cur] >= 0) {
        const IRInst *d = &fn->insts.data[udef[cur]];
        if (d->op == IR_SEXT && d->a >= 0 && d->a < nv) {
            IRValue inner = d->a;
            if (udef[inner] >= 0) {
                const IRInst *ad = &fn->insts.data[udef[inner]];
                if ((ad->op == IR_ADD || ad->op == IR_SUB) && !ad->is_float
                    && !ad->is_unsigned) {
                    if (ad->b >= 0 && ad->b < nv && is_const[ad->b]
                        && cval[ad->b] >= -1024 && cval[ad->b] <= 1024) {
                        int64_t delta = (ad->op == IR_SUB) ? -cval[ad->b] : cval[ad->b];
                        disp = delta * scale;
                        cur = ad->a;
                    } else if (ad->op == IR_ADD && ad->a >= 0 && ad->a < nv
                               && is_const[ad->a]
                               && cval[ad->a] >= -1024 && cval[ad->a] <= 1024) {
                        disp = cval[ad->a] * scale;
                        cur = ad->b;
                    } else {
                        cur = inner;
                    }
                } else {
                    cur = inner;
                }
            } else {
                cur = inner;
            }
        }
    }
    *idx_out = cur;
    *scale_out = scale;
    *disp_out = disp;
    return 1;
}

static void mem_decompose_ptr(const IRFunction *fn, const int *udef,
                              const char *is_const, const int64_t *cval,
                              IRValue ptr, MemKey *out) {
    int nv = fn->next_value_id;
    memset(out, 0, sizeof(*out));
    out->obj_kind = 0;
    out->base_v = ptr;
    out->idx_v = -1;
    out->idx_scale = 0;
    out->off = 0;

    IRValue cur = ptr;
    for (int depth = 0; depth < 8 && cur >= 0 && cur < nv && udef[cur] >= 0; depth++) {
        const IRInst *d = &fn->insts.data[udef[cur]];
        if (d->op == IR_COPY && d->a >= 0) {
            cur = d->a;
            continue;
        }
        if (d->op == IR_ADD && !d->is_float) {
            if (d->b >= 0 && d->b < nv && is_const[d->b]) {
                out->off += cval[d->b];
                cur = d->a;
                continue;
            }
            if (d->a >= 0 && d->a < nv && is_const[d->a]) {
                out->off += cval[d->a];
                cur = d->b;
                continue;
            }
            /* base + scaled_index (only peel one index layer). */
            if (out->idx_v < 0) {
                int a_is_obj = (d->a >= 0 && d->a < nv && udef[d->a] >= 0
                                && (fn->insts.data[udef[d->a]].op == IR_GADDR
                                    || fn->insts.data[udef[d->a]].op == IR_GADDR_TLS
                                    || fn->insts.data[udef[d->a]].op == IR_ADDR));
                int b_is_obj = (d->b >= 0 && d->b < nv && udef[d->b] >= 0
                                && (fn->insts.data[udef[d->b]].op == IR_GADDR
                                    || fn->insts.data[udef[d->b]].op == IR_GADDR_TLS
                                    || fn->insts.data[udef[d->b]].op == IR_ADDR));
                if (a_is_obj && !b_is_obj) {
                    int64_t disp = 0;
                    mem_peel_scaled_idx(fn, udef, is_const, cval, d->b,
                                        &out->idx_v, &out->idx_scale, &disp);
                    out->off += disp;
                    cur = d->a;
                    continue;
                }
                if (b_is_obj && !a_is_obj) {
                    int64_t disp = 0;
                    mem_peel_scaled_idx(fn, udef, is_const, cval, d->a,
                                        &out->idx_v, &out->idx_scale, &disp);
                    out->off += disp;
                    cur = d->b;
                    continue;
                }
                /* Also peel pointer-param + scaled_index when one side is MUL/SHL/SEXT. */
                int b_is_idx = (d->b >= 0 && d->b < nv && udef[d->b] >= 0
                                && (fn->insts.data[udef[d->b]].op == IR_MUL
                                    || fn->insts.data[udef[d->b]].op == IR_SHL
                                    || fn->insts.data[udef[d->b]].op == IR_SEXT));
                if (b_is_idx) {
                    int64_t disp = 0;
                    mem_peel_scaled_idx(fn, udef, is_const, cval, d->b,
                                        &out->idx_v, &out->idx_scale, &disp);
                    out->off += disp;
                    cur = d->a;
                    continue;
                }
            }
            break;
        }
        if (d->op == IR_SUB && !d->is_float && d->b >= 0 && d->b < nv && is_const[d->b]) {
            out->off -= cval[d->b];
            cur = d->a;
            continue;
        }
        if ((d->op == IR_GADDR || d->op == IR_GADDR_TLS) && d->call_name) {
            out->obj_kind = 1;
            out->gname = d->call_name;
            out->base_v = -1;
            return;
        }
        if (d->op == IR_ADDR && d->a >= 0) {
            out->obj_kind = 2;
            out->base_v = d->a;
            return;
        }
        break;
    }
    out->base_v = cur;
}

/* True if global symbol `name` is a concrete non-aliased definition in `ir`. */
static int mem_global_distinct_ok(const IRModule *ir, const char *name) {
    if (!ir || !name) return 0;
    for (size_t i = 0; i < ir->aliases.len; i++) {
        if ((ir->aliases.data[i].name && strcmp(ir->aliases.data[i].name, name) == 0)
            || (ir->aliases.data[i].target && strcmp(ir->aliases.data[i].target, name) == 0))
            return 0;
    }
    for (size_t i = 0; i < ir->globals.len; i++) {
        if (ir->globals.data[i].name && strcmp(ir->globals.data[i].name, name) == 0)
            return !ir->globals.data[i].is_weak;
    }
    return 0;
}

static int mem_global_is_tls(const IRModule *ir, const char *name) {
    if (!ir || !name) return 0;
    for (size_t i = 0; i < ir->globals.len; i++) {
        if (ir->globals.data[i].name && strcmp(ir->globals.data[i].name, name) == 0)
            return ir->globals.data[i].is_tls;
    }
    return 0;
}

/* Alias classification:
 *   0 = provably disjoint (no alias)
 *   1 = may alias
 *   2 = exact must-alias (same base, offset, and width) */
static int mem_alias(const IRModule *ir, const MemKey *a, int wa,
                     const MemKey *b, int wb) {
    int same_base = 0;
    if (a->obj_kind == b->obj_kind && a->idx_v == b->idx_v
        && a->idx_scale == b->idx_scale) {
        if (a->obj_kind == 1)
            same_base = (a->gname && b->gname && strcmp(a->gname, b->gname) == 0);
        else
            same_base = (a->base_v >= 0 && a->base_v == b->base_v);
    }
    if (same_base) {
        if (a->off == b->off && wa == wb) return 2;
        if (a->off + wa <= b->off || b->off + wb <= a->off) return 0;
        return 1;
    }
    /* Distinct named non-aliased globals / allocas never alias. */
    if (a->obj_kind == 1 && b->obj_kind == 1
        && a->gname && b->gname && strcmp(a->gname, b->gname) != 0
        && mem_global_distinct_ok(ir, a->gname)
        && mem_global_distinct_ok(ir, b->gname))
        return 0;
    if (a->obj_kind == 2 && b->obj_kind == 2 && a->base_v != b->base_v)
        return 0;
    if ((a->obj_kind == 1 && b->obj_kind == 2)
        || (a->obj_kind == 2 && b->obj_kind == 1))
        return 0;
    return 1;
}

static int licm_fn_is_pure(const IRFunction *callee);
static const IRFunction *licm_find_fn(const IRModule *ir, const char *name);
static int o1_is_pure_bit_builtin(const IRInst *inst);

static int opt_local_mem(const IRModule *ir, IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_setjmp_or_asm(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    char *dead_inst = xmalloc(fn->insts.len);
    memset(dead_inst, 0, fn->insts.len);
    int changed = 0;

    /* Process blocks in RPO order so single-predecessor blocks safely inherit
     * tracked memory values from their unique predecessor (cross-block load
     * forwarding for `while (s[i] != 0) { ... s[i] ... }` and `if/else if`
     * chains on struct fields). */
    int *rpo = cfg_rpo(&cfg);
    int *order = xmalloc((cfg.num ? cfg.num : 1) * sizeof(int));
    for (size_t i = 0; i < cfg.num; i++) order[i] = -1;
    for (size_t b = 0; b < cfg.num; b++) {
        if (rpo && rpo[b] >= 0 && (size_t)rpo[b] < cfg.num)
            order[rpo[b]] = (int)b;
    }
    MemSlot (*end_slots)[32] = xmalloc((cfg.num ? cfg.num : 1) * sizeof(*end_slots));
    int *end_nslots = xmalloc((cfg.num ? cfg.num : 1) * sizeof(int));
    char *blk_done = xmalloc(cfg.num ? cfg.num : 1);
    memset(end_nslots, 0, (cfg.num ? cfg.num : 1) * sizeof(int));
    memset(blk_done, 0, cfg.num ? cfg.num : 1);
    /* Two-predecessor redundant loads: both arms already hold the same
     * memory value, so the join reloads it.  A phi (two COPYs) keeps it
     * in a register.  The address SSA must not be redefined in either
     * predecessor, or a loop phi would alias the wrong iteration. */
    enum { LOAD_PHI_MAX = 48 };
    struct { size_t at; int p0, p1; IRValue v0, v1, phi; } load_phi[LOAD_PHI_MAX];
    int n_load_phi = 0;

    for (size_t ri = 0; ri < cfg.num; ri++) {
        if (order[ri] < 0) continue;
        size_t bi = (size_t)order[ri];
        const CFGBlock *blk = &cfg.blocks[bi];
        MemSlot slots[32];
        int nslots = 0;
        int mem_killed = 0;
        if (blk->num_preds == 1) {
            int p = blk->preds[0];
            if (p >= 0 && (size_t)p < cfg.num && p != (int)bi && blk_done[p]) {
                /* Inherit loads across the fall-through edge.  Stores stay
                 * behind: a live store widens the value's range across the
                 * whole chain and costs more than reloading it. */
                for (int s = 0; s < end_nslots[p]; s++) {
                    if (end_slots[p][s].width > 8 || end_slots[p][s].from_store)
                        continue;
                    slots[nslots] = end_slots[p][s];
                    slots[nslots].was_read = 1;
                    slots[nslots].store_idx = -1;
                    nslots++;
                }
            }
        }

        for (size_t i = blk->start; i < blk->end; i++) {
            IRInst *in = &fn->insts.data[i];

            /* Invalidate any tracked slot whose value or key SSA is overwritten. */
            if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op)) {
                IRValue wd = in->dst;
                int w = 0;
                for (int s = 0; s < nslots; s++) {
                    if (slots[s].val == wd || slots[s].key.base_v == wd
                        || slots[s].key.idx_v == wd)
                        continue;
                    slots[w++] = slots[s];
                }
                nslots = w;
            }

            if (in->op == IR_CALL || in->op == IR_ASM || opt_op_vec_store(in->op)
                || in->is_volatile) {
                /* gcc -fipa-modref + -ftree-fre: a direct call to a callee
                 * with no stores/calls/asm (licm_fn_is_pure) or a pure bit
                 * builtin cannot change memory, so tracked loads stay
                 * valid across it.  Anything else clobbers every slot. */
                int keep_slots = 0;
                if (in->op == IR_CALL && !in->is_volatile && in->call_name
                    && in->call_callee < 0) {
                    if (o1_is_pure_bit_builtin(in)) {
                        keep_slots = 1;
                    }
                    /* A licm-pure static callee also keeps slots in
                     * principle, but extending a prior load's live range
                     * across the call miscompiled pr68506 (the extended
                     * value's home was reused by the inner-loop exit phi
                     * copy, corrupting x).  Until that RA interaction is
                     * understood, only inline bit builtins (no real call)
                     * keep slots. */
                }
                if (!keep_slots) {
                    nslots = 0;
                    mem_killed = 1;
                }
                continue;
            }

            if (in->op == IR_LOAD_PTR || in->op == IR_LOAD) {
                int w = in->width;
                int isf = opt_val_float(fn, in->dst);
                int is_ld = opt_val_is_ld(fn, in->dst);
                if (w != 1 && w != 2 && w != 4 && w != 8 && !(w == 16 && is_ld))
                    continue;
                if (!is_ld && isf > 1) continue;
                MemKey k;
                if (in->op == IR_LOAD) {
                    k.obj_kind = 2;
                    k.base_v = in->a;
                    k.gname = NULL;
                    k.off = 0;
                    k.idx_v = -1;
                    k.idx_scale = 0;
                } else {
                    mem_decompose_ptr(fn, udef, is_const, cval, in->a, &k);
                }

                int hit = -1;
                for (int s = 0; s < nslots; s++) {
                    int al = mem_alias(ir, &k, w, &slots[s].key, slots[s].width);
                    if (al == 2 && slots[s].is_float == (isf ? 1 : 0)) {
                        int val_w = opt_val_width(fn, slots[s].val);
                        int ok_fwd = 0;
                        if (w >= 4) {
                            ok_fwd = (val_w == w);
                        } else {
                            /* Narrow 1/2-byte loads: only forward from an
                             * identically-signed prior load (upper bits match). */
                            ok_fwd = (!slots[s].from_store
                                      && slots[s].is_unsigned == in->is_unsigned
                                      && val_w == opt_val_width(fn, in->dst));
                        }
                        if (ok_fwd && opt_val_float(fn, slots[s].val) == isf
                            && opt_val_is_ld(fn, slots[s].val) == is_ld) {
                            hit = s;
                            break;
                        }
                        slots[s].was_read = 1;
                    } else if (al != 0) {
                        slots[s].was_read = 1;
                    }
                }
                if (hit >= 0) {
                    in->op = IR_COPY;
                    in->a = slots[hit].val;
                    in->b = -1;
                    in->imm = 0;
                    changed = 1;
                } else if (!mem_killed && blk->num_preds == 2
                           && n_load_phi < LOAD_PHI_MAX
                           && !in->is_volatile && !is_ld && w >= 4) {
                    int p0 = blk->preds[0], p1 = blk->preds[1];
                    int s0 = -1, s1 = -1;
                    int ready = p0 >= 0 && p1 >= 0 && (size_t)p0 < cfg.num && (size_t)p1 < cfg.num
                        && blk_done[p0] && blk_done[p1] && p0 != (int)bi && p1 != (int)bi;
                    if (ready) {
                        for (int s = 0; s < end_nslots[p0]; s++) {
                            if (mem_alias(ir, &k, w, &end_slots[p0][s].key,
                                          end_slots[p0][s].width) == 2
                                && end_slots[p0][s].is_float == (isf ? 1 : 0)
                                && opt_val_width(fn, end_slots[p0][s].val) == w
                                && opt_val_float(fn, end_slots[p0][s].val) == isf)
                                s0 = s;
                        }
                        for (int s = 0; s < end_nslots[p1]; s++) {
                            if (mem_alias(ir, &k, w, &end_slots[p1][s].key,
                                          end_slots[p1][s].width) == 2
                                && end_slots[p1][s].is_float == (isf ? 1 : 0)
                                && opt_val_width(fn, end_slots[p1][s].val) == w
                                && opt_val_float(fn, end_slots[p1][s].val) == isf)
                                s1 = s;
                        }
                    }
                    int stable = s0 >= 0 && s1 >= 0;
                    if (stable) {
                        IRValue watch[2] = { k.base_v, k.idx_v };
                        for (int wi = 0; wi < 2 && stable; wi++) {
                            IRValue wv = watch[wi];
                            if (wv < 0) continue;
                            for (int pi = 0; pi < 2 && stable; pi++) {
                                int pb = pi ? p1 : p0;
                                for (size_t ii = cfg.blocks[pb].start;
                                     ii < cfg.blocks[pb].end; ii++) {
                                    const IRInst *d = &fn->insts.data[ii];
                                    if (d->dst == wv && !opt_op_vec_store(d->op)) {
                                        stable = 0;
                                        break;
                                    }
                                    if (d->op == IR_CALL && (d->b == wv || d->c == wv || d->d == wv)) {
                                        stable = 0;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    if (stable) {
                        IRValue v0 = end_slots[p0][s0].val;
                        IRValue v1 = end_slots[p1][s1].val;
                        if (v0 == v1) {
                            in->op = IR_COPY;
                            in->a = v0;
                            in->b = -1;
                            in->imm = 0;
                            changed = 1;
                        } else {
                            IRValue phi = fn->next_value_id++;
                            opt_set_value_meta(fn, phi, w, in->is_unsigned, isf ? 1 : 0);
                            load_phi[n_load_phi].at = i;
                            load_phi[n_load_phi].p0 = p0;
                            load_phi[n_load_phi].p1 = p1;
                            load_phi[n_load_phi].v0 = v0;
                            load_phi[n_load_phi].v1 = v1;
                            load_phi[n_load_phi].phi = phi;
                            n_load_phi++;
                            changed = 1;
                        }
                    }
                    if (nslots >= 32) {
                        memmove(&slots[0], &slots[1], 31 * sizeof(MemSlot));
                        nslots = 31;
                    }
                    slots[nslots].key = k;
                    slots[nslots].width = w;
                    slots[nslots].is_float = isf ? 1 : 0;
                    slots[nslots].is_unsigned = in->is_unsigned;
                    slots[nslots].val = in->dst;
                    slots[nslots].from_store = 0;
                    slots[nslots].was_read = 1;
                    slots[nslots].store_idx = -1;
                    nslots++;
                } else {
                    if (nslots >= 32) {
                        memmove(&slots[0], &slots[1], 31 * sizeof(MemSlot));
                        nslots = 31;
                    }
                    slots[nslots].key = k;
                    slots[nslots].width = w;
                    slots[nslots].is_float = isf ? 1 : 0;
                    slots[nslots].is_unsigned = in->is_unsigned;
                    slots[nslots].val = in->dst;
                    slots[nslots].from_store = 0;
                    slots[nslots].was_read = 1;
                    slots[nslots].store_idx = -1;
                    nslots++;
                }
                continue;
            }

            if (in->op == IR_STORE_PTR || in->op == IR_STORE) {
                int w = in->width;
                int isf = opt_val_float(fn, in->b);
                int is_ld = opt_val_is_ld(fn, in->b);
                if ((w != 1 && w != 2 && w != 4 && w != 8 && !(w == 16 && is_ld))
                    || (!is_ld && isf > 1)) {
                    nslots = 0;
                    continue;
                }
                MemKey k;
                if (in->op == IR_STORE) {
                    k.obj_kind = 2;
                    k.base_v = in->a;
                    k.gname = NULL;
                    k.off = 0;
                    k.idx_v = -1;
                    k.idx_scale = 0;
                } else {
                    mem_decompose_ptr(fn, udef, is_const, cval, in->a, &k);
                }

                int nw = 0;
                for (int s = 0; s < nslots; s++) {
                    int al = mem_alias(ir, &k, w, &slots[s].key, slots[s].width);
                    if (al == 0) {
                        slots[nw++] = slots[s];
                    } else if (al == 2 && slots[s].from_store
                               && !slots[s].was_read && slots[s].store_idx >= 0) {
                        /* Overwritten before any aliasing read: dead store! */
                        dead_inst[slots[s].store_idx] = 1;
                        changed = 1;
                    }
                }
                nslots = nw;
                if (nslots >= 32) {
                    memmove(&slots[0], &slots[1], 31 * sizeof(MemSlot));
                    nslots = 31;
                }
                slots[nslots].key = k;
                slots[nslots].width = w;
                slots[nslots].is_float = isf ? 1 : 0;
                slots[nslots].is_unsigned = in->is_unsigned;
                slots[nslots].val = in->b;
                slots[nslots].from_store = 1;
                slots[nslots].was_read = 0;
                slots[nslots].store_idx = (int)i;
                nslots++;
            }
        }
        end_nslots[bi] = nslots;
        for (int s = 0; s < nslots; s++) end_slots[bi][s] = slots[s];
        blk_done[bi] = 1;
    }

    free(order);
    free(rpo);
    free(end_slots);
    free(end_nslots);
    free(blk_done);

    if (n_load_phi > 0) {
        typedef struct { size_t at; IRValue phi, val; } LoadPhiIns;
        LoadPhiIns *ins = xmalloc((size_t)n_load_phi * 2 * sizeof(LoadPhiIns));
        int nins = 0;
        for (int pi = 0; pi < n_load_phi; pi++) {
            int preds[2] = { load_phi[pi].p0, load_phi[pi].p1 };
            IRValue vals[2] = { load_phi[pi].v0, load_phi[pi].v1 };
            size_t load_at = load_phi[pi].at;
            fn->insts.data[load_at].op = IR_COPY;
            fn->insts.data[load_at].a = load_phi[pi].phi;
            fn->insts.data[load_at].b = -1;
            fn->insts.data[load_at].imm = 0;
            for (int s = 0; s < 2; s++) {
                const CFGBlock *pb = &cfg.blocks[preds[s]];
                size_t at = pb->end;
                if (at > pb->start) {
                    IROpcode op = fn->insts.data[at - 1].op;
                    if (op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
                        || op == IR_JMP_PTR || op == IR_RETURN)
                        at = at - 1;
                }
                ins[nins].at = at;
                ins[nins].phi = load_phi[pi].phi;
                ins[nins].val = vals[s];
                nins++;
            }
        }
        IRInstArray out;
        out.data = xmalloc((fn->insts.len + (size_t)nins) * sizeof(IRInst));
        out.len = 0;
        out.cap = fn->insts.len + (size_t)nins;
        for (size_t i = 0; i <= fn->insts.len; i++) {
            for (int k = 0; k < nins; k++) {
                if (ins[k].at != i) continue;
                size_t loc_at = ins[k].at < fn->insts.len ? ins[k].at : fn->insts.len - 1;
                IRInst cp = opt_make_inst(IR_COPY, ins[k].phi, ins[k].val, -1,
                                          0, opt_val_width(fn, ins[k].phi),
                                          opt_val_unsigned(fn, ins[k].phi), 0,
                                          fn->insts.data[loc_at].loc);
                opt_push_inst(&out, cp);
            }
            if (i == fn->insts.len) break;
            if (dead_inst[i]) {
                opt_free_inst_aux(&fn->insts.data[i]);
                continue;
            }
            opt_push_inst_p(&out, &fn->insts.data[i]);
        }
        free(fn->insts.data);
        fn->insts = out;
        free(ins);
        free(dead_inst);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        cfg_free(&cfg);
        return 1;
    }

    int any_dead = 0;
    for (size_t i = 0; i < fn->insts.len; i++) if (dead_inst[i]) { any_dead = 1; break; }
    if (any_dead) {
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (dead_inst[i]) {
                opt_free_inst_aux(&fn->insts.data[i]);
                continue;
            }
            fn->insts.data[w++] = fn->insts.data[i];
        }
        fn->insts.len = w;
    }

    free(dead_inst);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    cfg_free(&cfg);
    return changed;
}

/* ================================================================== */
/* opt_bypass_agg_copy — O1: bypass a temporary aggregate copy        */
/*                                                                     */
/* A non-escaping local aggregate is sometimes filled field by field  */
/* and then copied out as one wide chunk, or copied in as one wide    */
/* chunk and then read field by field.  gcc -O1 stores/loads the     */
/* fields at the other object directly.  This pass does that when    */
/* the local is only a bounce buffer for one wide copy.              */
/* ================================================================== */

static int agg_same_object(const MemKey *a, const MemKey *b) {
    if (a->obj_kind != b->obj_kind) return 0;
    if (a->idx_v != b->idx_v || a->idx_scale != b->idx_scale) return 0;
    if (a->obj_kind == 1)
        return a->gname && b->gname && strcmp(a->gname, b->gname) == 0;
    return a->base_v >= 0 && a->base_v == b->base_v;
}

static int agg_contained(const MemKey *inner, int iw, const MemKey *outer, int ow) {
    if (!agg_same_object(inner, outer)) return 0;
    if (iw <= 0 || ow <= 0) return 0;
    if (inner->off < outer->off) return 0;
    if (inner->off + iw > outer->off + ow) return 0;
    return 1;
}

static int agg_is_load(IROpcode op) {
    return op == IR_LOAD || op == IR_LOAD_PTR;
}
static int agg_is_store(IROpcode op) {
    return op == IR_STORE || op == IR_STORE_PTR;
}

static void agg_key_of_access(const IRFunction *fn, const int *udef,
                              const char *is_const, const int64_t *cval,
                              const IRInst *in, MemKey *out) {
    if (in->op == IR_LOAD || in->op == IR_STORE) {
        memset(out, 0, sizeof(*out));
        out->obj_kind = 2;
        out->base_v = in->a;
        out->idx_v = -1;
        out->idx_scale = 0;
        out->off = 0;
        return;
    }
    mem_decompose_ptr(fn, udef, is_const, cval, in->a, out);
}

static int agg_next_real(const IRFunction *fn, size_t i) {
    size_t j = i + 1;
    while (j < fn->insts.len && fn->insts.data[j].op == IR_DBG_VALUE)
        j++;
    if (j >= fn->insts.len) return -1;
    return (int)j;
}

/* Walk forward from just after `from_idx` and see whether any instruction
 * classified by `is_clobber` lies on a path to `to_idx` before `to_idx`.
 * Reaching `stop_idx` (usually the refreshing copy) ends that path.
 * Returns 1 if a clobber is on some path, 0 if every path to `to_idx` is clean.
 * If `to_idx` is never reached, returns 0 and sets *reached = 0. */
static int agg_path_has_clobber(const IRFunction *fn, const CFG *cfg,
                                const int *inst_blk,
                                int from_idx, int to_idx, int stop_idx,
                                int (*is_clobber)(void *, int), void *ctx,
                                int *reached) {
    size_t n = fn->insts.len;
    if (reached) *reached = 0;
    if (n == 0 || from_idx < 0 || to_idx < 0) return 0;
    char *vis = xmalloc(n * 2);
    memset(vis, 0, n * 2);
    int *q = xmalloc(n * 2 * sizeof(int));
    int qh = 0, qt = 0;
    int bad = 0;

    /* seed: instruction after from_idx */
    int b = inst_blk[from_idx];
    if (b >= 0 && (size_t)b < cfg->num) {
        if ((size_t)from_idx + 1 < cfg->blocks[b].end) {
            int nx = from_idx + 1;
            vis[nx * 2] = 1;
            q[qt++] = nx * 2;
        } else {
            for (size_t s = 0; s < cfg->blocks[b].num_succs; s++) {
                int sb = cfg->blocks[b].succs[s];
                if (sb < 0 || (size_t)sb >= cfg->num) continue;
                if (cfg->blocks[sb].start < cfg->blocks[sb].end) {
                    int nx = (int)cfg->blocks[sb].start;
                    vis[nx * 2] = 1;
                    q[qt++] = nx * 2;
                }
            }
        }
    }

    while (qh < qt && !bad) {
        int st = q[qh++];
        int idx = st / 2;
        int seen = st & 1;
        if (idx < 0 || (size_t)idx >= n) continue;
        if (idx == stop_idx && idx != to_idx) continue;
        int cl = seen;
        if (idx != to_idx && is_clobber(ctx, idx)) cl = 1;
        if (idx == to_idx) {
            if (reached) *reached = 1;
            if (cl) bad = 1;
            continue;
        }
        int bb = inst_blk[idx];
        if (bb < 0 || (size_t)bb >= cfg->num) continue;
        if ((size_t)idx + 1 < cfg->blocks[bb].end) {
            int nx = idx + 1;
            if (!vis[nx * 2 + cl]) {
                vis[nx * 2 + cl] = 1;
                q[qt++] = nx * 2 + cl;
            }
        } else {
            for (size_t s = 0; s < cfg->blocks[bb].num_succs; s++) {
                int sb = cfg->blocks[bb].succs[s];
                if (sb < 0 || (size_t)sb >= cfg->num) continue;
                if (cfg->blocks[sb].start < cfg->blocks[sb].end) {
                    int nx = (int)cfg->blocks[sb].start;
                    if (!vis[nx * 2 + cl]) {
                        vis[nx * 2 + cl] = 1;
                        q[qt++] = nx * 2 + cl;
                    }
                }
            }
        }
    }
    free(vis);
    free(q);
    return bad;
}

typedef struct AggClobCtx {
    const IRModule *ir;
    const IRFunction *fn;
    const int *udef;
    const char *is_const;
    const int64_t *cval;
    MemKey obj;
    int obj_w;
    int mode; /* 1 = writes to obj, 2 = reads or writes to obj */
    const char *local_nonescape; /* indexed by alloca id, 1 if non-escaping */
    int nv;
} AggClobCtx;

static int agg_inst_clobbers(void *vctx, int idx) {
    AggClobCtx *c = vctx;
    const IRInst *in = &c->fn->insts.data[idx];
    if (in->op == IR_CALL || in->op == IR_ASM) {
        if (c->obj.obj_kind == 2 && c->obj.base_v >= 0 && c->obj.base_v < c->nv
            && c->local_nonescape && c->local_nonescape[c->obj.base_v])
            return 0;
        return 1;
    }
    if ((c->mode != 3 && agg_is_store(in->op)) || ((c->mode == 2 || c->mode == 3) && agg_is_load(in->op))) {
        if (in->is_volatile) return 1;
        MemKey k;
        agg_key_of_access(c->fn, c->udef, c->is_const, c->cval, in, &k);
        int w = in->width > 0 ? in->width : 8;
        if (mem_alias(c->ir, &k, w, &c->obj, c->obj_w) != 0) return 1;
    }
    return 0;
}

static int agg_def_dominates_inst(const IRFunction *fn, const CFG *cfg,
                                  const DomTree *dt, const int *inst_blk,
                                  const int *udef, IRValue v, int use_idx) {
    int nv = fn->next_value_id;
    if (v < 0 || v >= nv) return 0;
    int di = udef[v];
    if (di < 0) {
        /* Parameters are defined at entry.  Treat as dominating if the value
         * is a parameter; otherwise unknown. */
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (fn->insts.data[i].op == IR_PARAM && fn->insts.data[i].dst == v)
                return 1;
        }
        return 0;
    }
    int db = inst_blk[di];
    int ub = inst_blk[use_idx];
    if (db < 0 || ub < 0) return 0;
    if (db == ub) return di < use_idx;
    return domtree_dominates(dt, db, ub);
}


typedef struct AggPrefix {
    int n;
    IRInst ins[24];
} AggPrefix;

static void agg_set_prefix_addr(IRFunction *fn, AggPrefix *pre, IRValue base_ptr,
                                int64_t delta, IRValue *out_ptr, SourceLoc loc) {
    if (delta == 0) {
        *out_ptr = base_ptr;
        return;
    }
    if (pre->n + 2 > 24) {
        *out_ptr = -1;
        return;
    }
    IRValue c = fn->next_value_id++;
    IRValue p = fn->next_value_id++;
    opt_set_value_meta(fn, c, 8, 1, 0);
    opt_set_value_meta(fn, p, 8, 1, 0);
    pre->ins[pre->n++] = opt_make_inst(IR_CONST, c, -1, -1, delta, 8, 1, 0, loc);
    pre->ins[pre->n++] = opt_make_inst(IR_ADD, p, base_ptr, c, 0, 8, 1, 0, loc);
    *out_ptr = p;
}


static int agg_pure_addr_op(IROpcode op) {
    return op == IR_CONST || op == IR_ADD || op == IR_SUB || op == IR_MUL
        || op == IR_SHL || op == IR_SEXT || op == IR_ZEXT || op == IR_GADDR
        || op == IR_COPY;
}

/* If `ptr` is computed after `before_idx` but from values that already exist
 * before `before_idx`, clone that pure address chain into `pre` and return the
 * cloned pointer.  Returns -1 if the chain cannot be hoisted. */
static IRValue agg_hoist_ptr(IRFunction *fn, const int *udef, const int *def_cnt,
                             int ptr, int before_idx, int limit_idx,
                             AggPrefix *pre) {
    int nv = fn->next_value_id;
    if (ptr < 0 || ptr >= nv) return -1;
    int di = udef[ptr];
    if (di < 0 || di >= (int)fn->insts.len) return -1;
    if (di < before_idx) return ptr;
    if (di >= limit_idx) return -1;

    char *mark = xmalloc(fn->insts.len);
    memset(mark, 0, fn->insts.len);
    int stack[64];
    int sp = 0;
    stack[sp++] = di;
    mark[di] = 1;
    int ok = 1;
    while (sp > 0 && ok) {
        int ii = stack[--sp];
        const IRInst *in = &fn->insts.data[ii];
        if (!agg_pure_addr_op(in->op)) { ok = 0; break; }
        IRValue ops[2] = { in->a, in->b };
        if (in->op == IR_GADDR || in->op == IR_CONST) continue;
        for (int k = 0; k < 2; k++) {
            IRValue v = ops[k];
            if (v < 0 || v >= nv) continue;
            int vd = udef[v];
            if (vd == -2) {
                /* Multiple definitions: reject if any def lies in
                 * [before_idx, ii). */
                for (size_t z = (size_t)before_idx; z < (size_t)ii; z++) {
                    const IRInst *d = &fn->insts.data[z];
                    if (d->dst == v) { ok = 0; break; }
                }
                continue;
            }
            if (vd < 0) continue;
            if (vd < before_idx) continue;
            if (vd >= limit_idx) { ok = 0; break; }
            if (!mark[vd]) {
                if (sp >= 64) { ok = 0; break; }
                mark[vd] = 1;
                stack[sp++] = vd;
            }
        }
    }
    if (!ok) { free(mark); return -1; }

    int *remap = xmalloc((size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) remap[v] = v;
    for (size_t ii = 0; ii < fn->insts.len; ii++) {
        if (!mark[ii]) continue;
        if (pre->n >= 24) { ok = 0; break; }
        IRInst cp = fn->insts.data[ii];
        if (cp.call_name) cp.call_name = xstrdup(cp.call_name);
        if (cp.call_args || cp.asm_constraints || cp.asm_clobbers) {
            ok = 0;
            break;
        }
        if (cp.dst >= 0 && cp.dst < nv) {
            IRValue nd = fn->next_value_id++;
            opt_set_value_meta(fn, nd, opt_val_width(fn, cp.dst),
                               opt_val_unsigned(fn, cp.dst),
                               opt_val_float(fn, cp.dst));
            remap[cp.dst] = nd;
            cp.dst = nd;
        }
        if (cp.a >= 0 && cp.a < nv) cp.a = remap[cp.a];
        if (cp.b >= 0 && cp.b < nv) cp.b = remap[cp.b];
        pre->ins[pre->n++] = cp;
    }
    IRValue outp = (ptr >= 0 && ptr < nv) ? remap[ptr] : -1;
    free(remap);
    free(mark);
    if (!ok) return -1;
    return outp;
}

static int opt_bypass_agg_copy(const IRModule *ir, IRFunction *fn, int want_debug) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    if (want_debug) return 0;
    if (fn_has_setjmp_or_asm(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build(&dt, &cfg);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++) {
        for (size_t ii = cfg.blocks[b].start; ii < cfg.blocks[b].end; ii++)
            inst_blk[ii] = (int)b;
    }

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    /* Pointers derived from allocas, and whether the alloca escapes. */
    int *alloca_of = xmalloc((size_t)nv * sizeof(int)); /* value -> alloca, or -1 */
    char *nonesc = xmalloc((size_t)nv);
    memset(nonesc, 0, (size_t)nv);
    for (int v = 0; v < nv; v++) alloca_of[v] = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv
            && in->alloca_bytes > 0 && in->alloca_bytes <= 64) {
            nonesc[in->dst] = 1;
            alloca_of[in->dst] = in->dst;
        }
    }
    for (int pass = 0; pass < 6; pass++) {
        int ch = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst < 0 || in->dst >= nv) continue;
            if (in->op == IR_ADDR && in->a >= 0 && in->a < nv && nonesc[in->a]) {
                if (alloca_of[in->dst] != in->a) { alloca_of[in->dst] = in->a; ch = 1; }
            } else if (in->op == IR_COPY && in->a >= 0 && in->a < nv && alloca_of[in->a] >= 0) {
                if (alloca_of[in->dst] != alloca_of[in->a]) {
                    alloca_of[in->dst] = alloca_of[in->a];
                    ch = 1;
                }
            } else if ((in->op == IR_ADD || in->op == IR_SUB) && !in->is_float) {
                int ca = (in->a >= 0 && in->a < nv) ? alloca_of[in->a] : -1;
                int cb = (in->b >= 0 && in->b < nv) ? alloca_of[in->b] : -1;
                int src = -1;
                if (ca >= 0 && in->b >= 0 && in->b < nv && is_const[in->b]) src = ca;
                else if (in->op == IR_ADD && cb >= 0 && in->a >= 0 && in->a < nv && is_const[in->a]) src = cb;
                if (src >= 0 && alloca_of[in->dst] != src) {
                    alloca_of[in->dst] = src;
                    ch = 1;
                }
            }
        }
        if (!ch) break;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ADDR || in->op == IR_ALLOCA || in->op == IR_LABEL
            || in->op == IR_DBG_VALUE)
            continue;
        /* Address operand of a memory access does not escape. */
        if (agg_is_load(in->op) || agg_is_store(in->op)) {
            if (in->op == IR_STORE || in->op == IR_STORE_PTR) {
                if (in->b >= 0 && in->b < nv && alloca_of[in->b] >= 0)
                    nonesc[alloca_of[in->b]] = 0; /* stored the pointer */
            }
            if (in->op == IR_LOAD || in->op == IR_STORE) continue;
            continue;
        }
        if (in->op == IR_COPY || in->op == IR_ADD || in->op == IR_SUB) {
            /* derived pointer itself may be checked at its uses */
            continue;
        }
        if (in->op == IR_CBR || in->op == IR_BR || in->op == IR_BR_TABLE) {
            /* b / call_args of branches are label ids, not SSA values. */
            if (in->op == IR_CBR && in->a >= 0 && in->a < nv && alloca_of[in->a] >= 0)
                nonesc[alloca_of[in->a]] = 0;
            continue;
        }
        IRValue ops[4] = { in->a, in->b, in->c, in->d };
        for (int k = 0; k < 4; k++) {
            IRValue v = ops[k];
            if (v >= 0 && v < nv && alloca_of[v] >= 0)
                nonesc[alloca_of[v]] = 0;
        }
        if (in->op == IR_CALL || in->op == IR_ASM) {
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv && alloca_of[av] >= 0)
                    nonesc[alloca_of[av]] = 0;
            }
        }
    }

    char *dead = xmalloc(fn->insts.len);
    memset(dead, 0, fn->insts.len);
    AggPrefix *prefix = xmalloc(fn->insts.len * sizeof(AggPrefix));
    memset(prefix, 0, fn->insts.len * sizeof(AggPrefix));
    char *retarget = xmalloc(fn->insts.len);
    memset(retarget, 0, fn->insts.len);
    IRValue *new_addr = xmalloc(fn->insts.len * sizeof(IRValue));
    for (size_t i = 0; i < fn->insts.len; i++) new_addr[i] = -1;

    int changed = 0;

    /* Find adjacent wide load/store copies. */
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *ld = &fn->insts.data[i];
        if (dead[i]) continue;
        if (!agg_is_load(ld->op) || ld->is_volatile) continue;
        if (ld->width != 8 && ld->width != 4) continue;
        if (ld->dst < 0) continue;
        if (opt_val_float(fn, ld->dst) || opt_val_is_ld(fn, ld->dst)) continue;
        int sj = agg_next_real(fn, i);
        if (sj < 0) continue;
        IRInst *st = &fn->insts.data[sj];
        if (!agg_is_store(st->op) || st->is_volatile) continue;
        if (st->width != ld->width) continue;
        if (st->b != ld->dst) continue;

        /* loaded value used only by this store? */
        int uses = 0;
        for (size_t u = 0; u < fn->insts.len; u++) {
            const IRInst *in = &fn->insts.data[u];
            if (in->a == ld->dst) uses++;
            if (in->op != IR_CBR && in->b == ld->dst) uses++;
            if (in->c == ld->dst) uses++;
            if (in->d == ld->dst) uses++;
            if (in->op == IR_CALL || in->op == IR_ASM) {
                for (int k = 0; k < in->call_nargs; k++)
                    if (in->call_args[k] == ld->dst) uses++;
            }
        }
        if (uses != 1) continue;

        MemKey ksrc, kdst;
        agg_key_of_access(fn, udef, is_const, cval, ld, &ksrc);
        agg_key_of_access(fn, udef, is_const, cval, st, &kdst);
        int src_local = (ksrc.obj_kind == 2 && ksrc.base_v >= 0 && ksrc.base_v < nv
                         && nonesc[ksrc.base_v]);
        int dst_local = (kdst.obj_kind == 2 && kdst.base_v >= 0 && kdst.base_v < nv
                         && nonesc[kdst.base_v]);
        if (src_local == dst_local) continue; /* neither or both */

        int wide_w = ld->width;

        if (dst_local && !src_local) {
            /* Copy-in: local := source.  Redirect later narrow loads of local
             * to source+delta, then drop the copy if local has no other use. */
            if (ld->op != IR_LOAD_PTR) continue; /* need a pointer to source */
            IRValue src_ptr = ld->a;
            int local = kdst.base_v;
            int nload = 0, nbad = 0;
            int load_idx[64];
            int nli = 0;
            for (size_t u = 0; u < fn->insts.len; u++) {
                const IRInst *in = &fn->insts.data[u];
                if ((int)u == (int)i || (int)u == sj) continue;
                if (!agg_is_load(in->op) && !agg_is_store(in->op)) continue;
                MemKey k;
                agg_key_of_access(fn, udef, is_const, cval, in, &k);
                if (!(k.obj_kind == 2 && k.base_v == local)) continue;
                int w = in->width;
                if (agg_is_store(in->op)) { nbad = 1; break; }
                if (in->is_volatile) { nbad = 1; break; }
                if (!agg_contained(&k, w, &kdst, wide_w)) { nbad = 1; break; }
                if (w >= wide_w) { nbad = 1; break; }
                if (nli < 64) load_idx[nli++] = (int)u;
                nload++;
            }
            if (nbad || nload == 0) continue;

            int all_ok = 1;
            for (int t = 0; t < nli; t++) {
                int ui = load_idx[t];
                /* copy store must dominate the narrow load */
                int cb = inst_blk[sj];
                int ub = inst_blk[ui];
                int dom = 0;
                if (cb >= 0 && ub >= 0) {
                    if (cb == ub) dom = sj < ui;
                    else dom = domtree_dominates(&dt, cb, ub);
                }
                if (!dom) { all_ok = 0; break; }
                if (!agg_def_dominates_inst(fn, &cfg, &dt, inst_blk, udef, src_ptr, ui)) {
                    all_ok = 0; break;
                }
                AggClobCtx ctx;
                memset(&ctx, 0, sizeof(ctx));
                ctx.ir = ir;
                ctx.fn = fn;
                ctx.udef = udef;
                ctx.is_const = is_const;
                ctx.cval = cval;
                ctx.local_nonescape = nonesc;
                ctx.nv = nv;
                ctx.obj = kdst;
                ctx.obj_w = wide_w;
                ctx.mode = 1; /* writes to local */
                int reached = 0;
                if (agg_path_has_clobber(fn, &cfg, inst_blk, sj, ui, sj,
                                         agg_inst_clobbers, &ctx, &reached) || !reached) {
                    all_ok = 0; break;
                }
                ctx.obj = ksrc;
                ctx.obj_w = wide_w;
                ctx.mode = 1; /* writes to source */
                reached = 0;
                if (agg_path_has_clobber(fn, &cfg, inst_blk, sj, ui, sj,
                                         agg_inst_clobbers, &ctx, &reached) || !reached) {
                    all_ok = 0; break;
                }
            }
            if (!all_ok) continue;

            {
            int saved_n[64];
            int pok = 1;
            for (int t = 0; t < nli; t++) saved_n[t] = prefix[load_idx[t]].n;
            for (int t = 0; t < nli; t++) {
                int ui = load_idx[t];
                IRInst *in = &fn->insts.data[ui];
                MemKey k;
                agg_key_of_access(fn, udef, is_const, cval, in, &k);
                int64_t delta = k.off - ksrc.off;
                IRValue np;
                agg_set_prefix_addr(fn, &prefix[ui], src_ptr, delta, &np, in->loc);
                if (np < 0) { pok = 0; break; }
                new_addr[ui] = np;
                retarget[ui] = 1;
            }
            if (!pok) {
                for (int t = 0; t < nli; t++) {
                    int ui = load_idx[t];
                    prefix[ui].n = saved_n[t];
                    retarget[ui] = 0;
                    new_addr[ui] = -1;
                }
                continue;
            }
            dead[i] = 1;
            dead[sj] = 1;
            changed = 1;
            }
        } else if (src_local && !dst_local) {
            /* Copy-out: fields stored into local, then local copied to dest.
             * Redirect those field stores to dest and drop the copy. */
            if (st->op != IR_STORE_PTR) continue;
            IRValue dst_ptr = st->a;
            int local = ksrc.base_v;
            int store_idx[64];
            int nsi = 0;
            int nbad = 0;
            unsigned cover = 0;
            for (size_t u = 0; u < fn->insts.len; u++) {
                const IRInst *in = &fn->insts.data[u];
                if ((int)u == (int)i || (int)u == sj) continue;
                if (!agg_is_load(in->op) && !agg_is_store(in->op)) continue;
                MemKey k;
                agg_key_of_access(fn, udef, is_const, cval, in, &k);
                if (!(k.obj_kind == 2 && k.base_v == local)) continue;
                if (agg_is_load(in->op)) { nbad = 1; break; }
                if (in->is_volatile) { nbad = 1; break; }
                int w = in->width;
                if (!agg_contained(&k, w, &ksrc, wide_w)) { nbad = 1; break; }
                if (w >= wide_w) { nbad = 1; break; }
                if (nsi < 64) store_idx[nsi++] = (int)u;
                int64_t rel = k.off - ksrc.off;
                for (int b = 0; b < w; b++) {
                    int bit = (int)rel + b;
                    if (bit >= 0 && bit < 32) cover |= (1u << bit);
                }
            }
            if (nbad || nsi == 0) continue;
            unsigned need = (wide_w >= 32) ? 0xffffffffu : ((1u << wide_w) - 1u);
            if ((cover & need) != need) continue;

            int earliest = store_idx[0];
            for (int t = 1; t < nsi; t++)
                if (store_idx[t] < earliest) earliest = store_idx[t];
            IRValue use_dst_ptr = dst_ptr;
            if (!agg_def_dominates_inst(fn, &cfg, &dt, inst_blk, udef, dst_ptr, earliest)) {
                IRValue hp = agg_hoist_ptr(fn, udef, def_cnt, dst_ptr, earliest, (int)i, &prefix[earliest]);
                if (hp < 0) continue;
                use_dst_ptr = hp;
            }

            int all_ok = 1;
            for (int t = 0; t < nsi; t++) {
                int ui = store_idx[t];
                /* The field store must reach this copy, and dest pointer must
                 * dominate the field store. */
                if (use_dst_ptr == dst_ptr && !agg_def_dominates_inst(fn, &cfg, &dt, inst_blk, udef, dst_ptr, ui)) {
                    all_ok = 0; break;
                }
                AggClobCtx ctx;
                memset(&ctx, 0, sizeof(ctx));
                ctx.ir = ir;
                ctx.fn = fn;
                ctx.udef = udef;
                ctx.is_const = is_const;
                ctx.cval = cval;
                ctx.local_nonescape = nonesc;
                ctx.nv = nv;
                /* reads or writes of dest between field store and copy */
                ctx.obj = kdst;
                ctx.obj_w = wide_w;
                ctx.mode = 2;
                int reached = 0;
                if (agg_path_has_clobber(fn, &cfg, inst_blk, ui, (int)i, -1,
                                         agg_inst_clobbers, &ctx, &reached) || !reached) {
                    all_ok = 0; break;
                }
                /* reads of local between field store and copy.  Other field
                 * stores to the local are redirected too, so they are not
                 * clobbers; only a load of the local would observe it. */
                ctx.obj = ksrc;
                ctx.obj_w = wide_w;
                ctx.mode = 3;
                reached = 0;
                if (agg_path_has_clobber(fn, &cfg, inst_blk, ui, (int)i, -1,
                                         agg_inst_clobbers, &ctx, &reached) || !reached) {
                    all_ok = 0; break;
                }
            }
            if (!all_ok) continue;

            {
            int saved_n[64];
            int pok = 1;
            for (int t = 0; t < nsi; t++) saved_n[t] = prefix[store_idx[t]].n;
            for (int t = 0; t < nsi; t++) {
                int ui = store_idx[t];
                IRInst *in = &fn->insts.data[ui];
                MemKey k;
                agg_key_of_access(fn, udef, is_const, cval, in, &k);
                int64_t delta = k.off - kdst.off;
                IRValue np;
                agg_set_prefix_addr(fn, &prefix[ui], use_dst_ptr, delta, &np, in->loc);
                if (np < 0) { pok = 0; break; }
                new_addr[ui] = np;
                retarget[ui] = 2;
            }
            if (!pok) {
                for (int t = 0; t < nsi; t++) {
                    int ui = store_idx[t];
                    prefix[ui].n = saved_n[t];
                    retarget[ui] = 0;
                    new_addr[ui] = -1;
                }
                continue;
            }
            dead[i] = 1;
            dead[sj] = 1;
            changed = 1;
            }
        }
    }

    if (changed) {
        size_t extra = 0;
        for (size_t i = 0; i < fn->insts.len; i++) extra += (size_t)prefix[i].n;
        IRInstArray out;
        memset(&out, 0, sizeof(out));
        out.data = xmalloc((fn->insts.len + extra + 1) * sizeof(IRInst));
        out.cap = fn->insts.len + extra + 1;
        out.len = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            for (int p = 0; p < prefix[i].n; p++)
                opt_push_inst(&out, prefix[i].ins[p]);
            if (dead[i]) {
                opt_free_inst_aux(&fn->insts.data[i]);
                continue;
            }
            IRInst cp = fn->insts.data[i];
            if (retarget[i]) {
                if (cp.op == IR_LOAD) cp.op = IR_LOAD_PTR;
                if (cp.op == IR_STORE) cp.op = IR_STORE_PTR;
                cp.a = new_addr[i];
            }
            opt_push_inst(&out, cp);
        }
        free(fn->insts.data);
        fn->insts = out;
    }

    free(inst_blk);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    free(alloca_of);
    free(nonesc);
    free(dead);
    free(prefix);
    free(retarget);
    free(new_addr);
    domtree_free(&dt);
    cfg_free(&cfg);
    return changed;
}


/* ================================================================== */
/* opt_forward_agg_call_ret — O1: keep a register-returned aggregate   */
/* in registers instead of storing it to a local and reloading it.    */
/*                                                                     */
/* A call returning a 1-2 eightbyte INTEGER aggregate can write       */
/* RAX(/RDX) straight into a caller slot (`dst < 0`, slot pointer in   */
/* `a`, `imm` = eightbyte count).  When that slot is a non-escaping    */
/* local whose only definition is this call and every access is an    */
/* eightbyte load of one of the returned eightbytes that the call     */
/* dominates with no intervening write, capture the eightbytes in SSA */
/* (`dst` / `b`) and turn the loads into COPYs.  gcc -O1 uses rax/rdx  */
/* directly after the call.                                           */
/* ================================================================== */

static int acr_is_slot_call(const IRInst *in) {
    return in->op == IR_CALL && !in->x87_pair && in->dst < 0 && in->a >= 0
        && in->imm >= 1 && in->imm <= 2;
}

typedef struct AcrClobCtx {
    const IRModule *ir;
    const IRFunction *fn;
    const int *udef;
    const char *is_const;
    const int64_t *cval;
    MemKey obj;       /* the local aggregate (whole alloca) */
    int obj_w;
    int def_idx;      /* the defining slot call, not a clobber */
} AcrClobCtx;

static int acr_inst_clobbers(void *vctx, int idx) {
    AcrClobCtx *c = vctx;
    const IRInst *in = &c->fn->insts.data[idx];
    if (idx == c->def_idx) return 0;
    if (in->op == IR_ASM) return 1;
    if (in->op == IR_CALL) {
        if (acr_is_slot_call(in)) {
            MemKey k;
            mem_decompose_ptr(c->fn, c->udef, c->is_const, c->cval, in->a, &k);
            if (k.obj_kind == 2 && k.base_v == c->obj.base_v) return 1;
        }
        for (int k = 0; k < in->call_nargs; k++) {
            IRValue av = in->call_args[k];
            MemKey k2;
            if (av < 0) continue;
            mem_decompose_ptr(c->fn, c->udef, c->is_const, c->cval, av, &k2);
            if (k2.obj_kind == 2 && k2.base_v == c->obj.base_v) return 1;
        }
        return 0;
    }
    if (agg_is_store(in->op)) {
        MemKey k;
        agg_key_of_access(c->fn, c->udef, c->is_const, c->cval, in, &k);
        int w = in->width > 0 ? in->width : 8;
        if (k.obj_kind == 2 && k.base_v == c->obj.base_v) return 1;
        if (mem_alias(c->ir, &k, w, &c->obj, c->obj_w) != 0) return 1;
    }
    return 0;
}

static int opt_forward_agg_call_ret(const IRModule *ir, IRFunction *fn,
                                    int want_debug) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    if (want_debug) return 0;
    if (fn_has_setjmp_or_asm(fn)) return 0;

    int has_cand = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (acr_is_slot_call(&fn->insts.data[i])) { has_cand = 1; break; }
    }
    if (!has_cand) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build(&dt, &cfg);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++) {
        for (size_t ii = cfg.blocks[b].start; ii < cfg.blocks[b].end; ii++)
            inst_blk[ii] = (int)b;
    }

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    /* Pointers derived from local allocas. */
    int *alloca_of = xmalloc((size_t)nv * sizeof(int));
    int *alloca_bytes = xmalloc((size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) { alloca_of[v] = -1; alloca_bytes[v] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv
            && in->alloca_bytes > 0) {
            alloca_of[in->dst] = in->dst;
            alloca_bytes[in->dst] = in->alloca_bytes;
        }
    }
    for (int pass = 0; pass < 6; pass++) {
        int ch = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst < 0 || in->dst >= nv) continue;
            if (in->op == IR_ADDR && in->a >= 0 && in->a < nv
                && alloca_of[in->a] == in->a) {
                if (alloca_of[in->dst] != in->a) { alloca_of[in->dst] = in->a; ch = 1; }
            } else if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                       && alloca_of[in->a] >= 0) {
                if (alloca_of[in->dst] != alloca_of[in->a]) {
                    alloca_of[in->dst] = alloca_of[in->a];
                    ch = 1;
                }
            } else if ((in->op == IR_ADD || in->op == IR_SUB) && !in->is_float) {
                int ca = (in->a >= 0 && in->a < nv) ? alloca_of[in->a] : -1;
                int cb = (in->b >= 0 && in->b < nv) ? alloca_of[in->b] : -1;
                int src = -1;
                if (ca >= 0 && in->b >= 0 && in->b < nv && is_const[in->b]) src = ca;
                else if (in->op == IR_ADD && cb >= 0 && in->a >= 0 && in->a < nv
                         && is_const[in->a]) src = cb;
                if (src >= 0 && alloca_of[in->dst] != src) {
                    alloca_of[in->dst] = src;
                    ch = 1;
                }
            }
        }
        if (!ch) break;
    }

    /* Escape: the local's address is used other than as the address of a
     * load/store or as the return slot of a register-returned call. */
    char *esc = xmalloc((size_t)nv);
    memset(esc, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ADDR || in->op == IR_ALLOCA || in->op == IR_LABEL
            || in->op == IR_DBG_VALUE)
            continue;
        if (agg_is_load(in->op) || agg_is_store(in->op)) {
            if (agg_is_store(in->op)) {
                IRValue sv = in->b;
                if (sv >= 0 && sv < nv && alloca_of[sv] >= 0)
                    esc[alloca_of[sv]] = 1; /* stored the pointer */
            }
            continue;
        }
        if (in->op == IR_COPY || in->op == IR_ADD || in->op == IR_SUB)
            continue;
        if (in->op == IR_BR || in->op == IR_BR_TABLE) continue;
        if (in->op == IR_CBR) {
            if (in->a >= 0 && in->a < nv && alloca_of[in->a] >= 0)
                esc[alloca_of[in->a]] = 1;
            continue;
        }
        IRValue ops[4] = { in->a, in->b, in->c, in->d };
        for (int k = 0; k < 4; k++) {
            IRValue v = ops[k];
            if (k == 0 && acr_is_slot_call(in)) continue;
            if (v >= 0 && v < nv && alloca_of[v] >= 0)
                esc[alloca_of[v]] = 1;
        }
        if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv
            && alloca_of[in->call_callee] >= 0)
            esc[alloca_of[in->call_callee]] = 1;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv && alloca_of[av] >= 0)
                    esc[alloca_of[av]] = 1;
            }
        }
    }

    int changed = 0;
    for (size_t ci = 0; ci < fn->insts.len; ci++) {
        IRInst *call = &fn->insts.data[ci];
        if (!acr_is_slot_call(call)) continue;
        int nret = (int)call->imm;
        MemKey ck;
        mem_decompose_ptr(fn, udef, is_const, cval, call->a, &ck);
        if (ck.obj_kind != 2 || ck.base_v < 0 || ck.base_v >= nv) continue;
        if (ck.idx_v >= 0 || ck.off != 0) continue;
        int local = ck.base_v;
        if (alloca_of[local] != local) continue;
        if (esc[local]) continue;
        int lbytes = alloca_bytes[local];
        if (lbytes < 8 * nret || lbytes > 16) continue;

        /* Classify every access to the local. */
        int bad = 0;
        int load_idx[64];
        int load_part[64];
        int nload = 0;
        for (size_t u = 0; u < fn->insts.len && !bad; u++) {
            const IRInst *in = &fn->insts.data[u];
            if (u != ci && acr_is_slot_call(in)) {
                MemKey k;
                mem_decompose_ptr(fn, udef, is_const, cval, in->a, &k);
                if (k.obj_kind == 2 && k.base_v == local) bad = 1;
                continue;
            }
            if (!agg_is_load(in->op) && !agg_is_store(in->op)) continue;
            MemKey k;
            agg_key_of_access(fn, udef, is_const, cval, in, &k);
            if (!(k.obj_kind == 2 && k.base_v == local)) continue;
            if (agg_is_store(in->op)) { bad = 1; break; }
            if (in->is_volatile || k.idx_v >= 0) { bad = 1; break; }
            if (in->dst < 0 || in->width != 8) { bad = 1; break; }
            if (opt_val_float(fn, in->dst) || opt_val_is_ld(fn, in->dst)) { bad = 1; break; }
            if (k.off != 0 && !(k.off == 8 && nret == 2)) { bad = 1; break; }
            if (nload >= 64) { bad = 1; break; }
            load_idx[nload] = (int)u;
            load_part[nload] = (k.off == 8) ? 1 : 0;
            nload++;
        }
        if (bad || nload == 0) continue;

        /* Each load: call dominates it, no clobber on any path between. */
        int all_ok = 1;
        for (int t = 0; t < nload && all_ok; t++) {
            int ui = load_idx[t];
            int cb = inst_blk[ci];
            int ub = inst_blk[ui];
            int dom = 0;
            if (cb >= 0 && ub >= 0) {
                if (cb == ub) dom = (int)ci < ui;
                else dom = domtree_dominates(&dt, cb, ub);
            }
            if (!dom) { all_ok = 0; break; }
            AcrClobCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.ir = ir;
            ctx.fn = fn;
            ctx.udef = udef;
            ctx.is_const = is_const;
            ctx.cval = cval;
            ctx.obj.obj_kind = 2;
            ctx.obj.base_v = local;
            ctx.obj.idx_v = -1;
            ctx.obj_w = lbytes;
            ctx.def_idx = (int)ci;
            int reached = 0;
            if (agg_path_has_clobber(fn, &cfg, inst_blk, (int)ci, ui, -1,
                                     acr_inst_clobbers, &ctx, &reached) || !reached)
                all_ok = 0;
        }
        if (!all_ok) continue;

        /* Commit: capture eightbytes in SSA and rewrite the loads. */
        IRValue lo = fn->next_value_id++;
        IRValue hi = -1;
        opt_set_value_meta(fn, lo, 8, 1, 0);
        if (nret == 2) {
            hi = fn->next_value_id++;
            opt_set_value_meta(fn, hi, 8, 1, 0);
        }
        call->dst = lo;
        call->b = hi;
        call->a = -1;
        call->imm = 0;
        for (int t = 0; t < nload; t++) {
            IRInst *ld = &fn->insts.data[load_idx[t]];
            ld->op = IR_COPY;
            ld->a = load_part[t] ? hi : lo;
            ld->b = -1;
            ld->imm = 0;
        }
        changed = 1;
    }

    free(inst_blk);
    free(def_cnt); free(udef); free(is_const); free(cval);
    free(alloca_of); free(alloca_bytes);
    free(esc);
    domtree_free(&dt);
    cfg_free(&cfg);
    return changed;
}


/* ================================================================== */
/* opt_loop_scalar_promote — Register-promote non-aliased scalar      */
/* globals accessed inside call-free natural loops                    */
/* ================================================================== */

static int opt_loop_scalar_promote(const IRModule *ir, IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    size_t nb = cfg.num;
    if (nb < 2) { cfg_free(&cfg); return 0; }

    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    /* Find all natural loops. */
    NatLoop *loops = NULL;
    int nloops = 0;
    int *hdr_to_loop = xmalloc(nb * sizeof(int));
    for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
    int *stk = xmalloc(nb * sizeof(int));
    for (size_t bi = 0; bi < nb; bi++) {
        const CFGBlock *b = &cfg.blocks[bi];
        for (size_t si = 0; si < b->num_succs; si++) {
            int h = b->succs[si];
            if (h < 0 || (size_t)h >= nb || !domtree_dominates(&dt, h, (int)bi)) continue;
            int li = hdr_to_loop[h];
            if (li < 0) {
                loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                li = nloops++;
                loops[li].header = h;
                loops[li].blocks = xmalloc(nb);
                memset(loops[li].blocks, 0, nb);
                loops[li].blocks[h] = 1;
                loops[li].size = 1;
                hdr_to_loop[h] = li;
            }
            size_t sp = 0;
            if (!loops[li].blocks[bi]) {
                loops[li].blocks[bi] = 1;
                loops[li].size++;
                stk[sp++] = (int)bi;
            }
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int pr = cfg.blocks[cur].preds[pi];
                    if (pr >= 0 && (size_t)pr < nb && !loops[li].blocks[pr]) {
                        loops[li].blocks[pr] = 1;
                        loops[li].size++;
                        stk[sp++] = pr;
                    }
                }
            }
        }
    }
    free(stk);
    free(hdr_to_loop);

    int promoted = 0;
    for (int li = 0; li < nloops && !promoted; li++) {
        int h = loops[li].header;
        const char *in_loop = loops[li].blocks;

        /* Require unique outside predecessor `pre` with num_succs == 1. */
        int pre = -1, n_pre = 0;
        for (size_t pi = 0; pi < cfg.blocks[h].num_preds; pi++) {
            int p = cfg.blocks[h].preds[pi];
            if (p >= 0 && (size_t)p < nb && !in_loop[p]) { pre = p; n_pre++; }
        }
        if (n_pre != 1 || pre < 0 || cfg.blocks[pre].num_succs != 1) continue;

        /* Require unique exit block `exit_blk` whose predecessors are ALL inside L. */
        int exit_blk = -1, bad_exit = 0;
        for (size_t bi = 0; bi < nb; bi++) {
            if (!in_loop[bi]) continue;
            for (size_t si = 0; si < cfg.blocks[bi].num_succs; si++) {
                int s = cfg.blocks[bi].succs[si];
                if (s >= 0 && (size_t)s < nb && !in_loop[s]) {
                    if (exit_blk < 0) exit_blk = s;
                    else if (exit_blk != s) bad_exit = 1;
                }
            }
        }
        if (bad_exit || exit_blk < 0) continue;
        for (size_t pi = 0; pi < cfg.blocks[exit_blk].num_preds; pi++) {
            int p = cfg.blocks[exit_blk].preds[pi];
            if (p < 0 || (size_t)p >= nb || !in_loop[p]) { bad_exit = 1; break; }
        }
        if (bad_exit) continue;

        /* Scan loop for calls/asm/volatile/aliasing pointers and candidate scalar globals. */
        int loop_bad = 0;
        const char *cand_name = NULL;
        int cand_w = 0, cand_u = 0, cand_f = 0;
        int cand_stores = 0;
        int cand_loads = 0;
        IRValue cand_store_val = -1;
        int cand_stores_invariant = 1;
        int has_unknown_mem = 0;

        for (size_t bi = 0; bi < nb && !loop_bad; bi++) {
            if (!in_loop[bi]) continue;
            for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_CALL || in->op == IR_ASM || in->op == IR_RETURN
                    || opt_op_vec_store(in->op) || in->is_volatile) {
                    loop_bad = 1;
                    break;
                }
                if (in->op == IR_LOAD_PTR || in->op == IR_STORE_PTR) {
                    MemKey k;
                    mem_decompose_ptr(fn, udef, is_const, cval, in->a, &k);
                    if (k.obj_kind == 1 && k.idx_v < 0 && k.off == 0
                        && mem_global_distinct_ok(ir, k.gname)
                        && (in->width == 4 || in->width == 8)) {
                        int isf = (in->op == IR_LOAD_PTR) ? opt_val_float(fn, in->dst)
                                                          : opt_val_float(fn, in->b);
                        int isld = (in->op == IR_LOAD_PTR) ? opt_val_is_ld(fn, in->dst)
                                                           : opt_val_is_ld(fn, in->b);
                        if (isld || isf > 1) { has_unknown_mem = 1; continue; }
                        if (!cand_name) {
                            cand_name = k.gname;
                            cand_w = in->width;
                            cand_u = in->is_unsigned;
                            cand_f = isf;
                        }
                        if (strcmp(cand_name, k.gname) == 0) {
                            if (in->width != cand_w || isf != cand_f) {
                                loop_bad = 1;
                                break;
                            }
                            if (in->op == IR_STORE_PTR) {
                                cand_stores++;
                                /* Track whether every store writes the same
                                 * loop-invariant value (gcc move-loop-stores). */
                                IRValue sv = in->b;
                                int peel = 0;
                                while (sv >= 0 && sv < nv && peel++ < 4
                                       && udef[sv] >= 0 && def_cnt[sv] == 1) {
                                    const IRInst *d = &fn->insts.data[udef[sv]];
                                    if (d->op != IR_COPY) break;
                                    sv = d->a;
                                }
                                int inv = 0;
                                if (sv >= 0 && sv < nv) {
                                    if (is_const[sv]) inv = 1;
                                    else if (udef[sv] >= 0) {
                                        int db = -1;
                                        for (size_t bj = 0; bj < nb; bj++) {
                                            if ((size_t)udef[sv] >= cfg.blocks[bj].start
                                                && (size_t)udef[sv] < cfg.blocks[bj].end) {
                                                db = (int)bj; break;
                                            }
                                        }
                                        if (db < 0 || !in_loop[db]) inv = 1;
                                    }
                                }
                                if (!inv) cand_stores_invariant = 0;
                                else if (cand_store_val < 0) cand_store_val = sv;
                                else if (cand_store_val != sv) {
                                    if (!(cand_store_val < nv && sv < nv
                                          && is_const[cand_store_val] && is_const[sv]
                                          && cval[cand_store_val] == cval[sv]))
                                        cand_stores_invariant = 0;
                                }
                            } else {
                                cand_loads++;
                            }
                        }
                    } else if (k.obj_kind != 1 && k.obj_kind != 2) {
                        has_unknown_mem = 1;
                    }
                }
            }
        }
        if (loop_bad || has_unknown_mem || !cand_name || cand_stores == 0) continue;
        /* Loop-invariant-only stores with no loads in the loop are
         * move-loop-stores territory.  Promoting them to a register creates
         * a loop-carried COPY of the invariant (and a dead preheader load);
         * leave the STORE in place for opt_move_loop_stores instead. */
        if (cand_stores_invariant && cand_loads == 0 && cand_store_val >= 0)
            continue;

        /* Verify no other GADDR of cand_name escapes inside this function (e.g.
         * address taken and stored to a pointer could alias if there were unknown
         * mem ops — already excluded by !has_unknown_mem — and also verify no
         * non-zero-offset access to cand_name inside the loop). */
        int offset_conflict = 0;
        for (size_t bi = 0; bi < nb && !offset_conflict; bi++) {
            if (!in_loop[bi]) continue;
            for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op != IR_LOAD_PTR && in->op != IR_STORE_PTR) continue;
                MemKey k;
                mem_decompose_ptr(fn, udef, is_const, cval, in->a, &k);
                if (k.obj_kind == 1 && k.gname && strcmp(k.gname, cand_name) == 0
                    && (k.idx_v >= 0 || k.off != 0))
                    offset_conflict = 1;
            }
        }
        if (offset_conflict) continue;

        /* Promote `cand_name` across loop L via a fresh unpinned scalar ALLOCA! */
        IRValue slot = fn->next_value_id++;
        IRValue g_pre = fn->next_value_id++;
        IRValue v_init = fn->next_value_id++;
        IRValue g_exit = fn->next_value_id++;
        IRValue v_fin = fn->next_value_id++;
        opt_set_value_meta(fn, slot, cand_w, cand_u, cand_f);
        opt_set_value_meta(fn, g_pre, 8, 1, 0);
        opt_set_value_meta(fn, v_init, cand_w, cand_u, cand_f);
        opt_set_value_meta(fn, g_exit, 8, 1, 0);
        opt_set_value_meta(fn, v_fin, cand_w, cand_u, cand_f);

        /* Preheader insertion point: right before terminator. */
        size_t pre_ins = cfg.blocks[pre].end;
        if (pre_ins > cfg.blocks[pre].start) {
            IROpcode lop = fn->insts.data[pre_ins - 1].op;
            if (lop == IR_BR || lop == IR_CBR || lop == IR_BR_TABLE
                || lop == IR_JMP_PTR || lop == IR_RETURN)
                pre_ins--;
        }
        /* Exit insertion point: right after exit block's IR_LABEL. */
        size_t exit_ins = cfg.blocks[exit_blk].start;
        if (exit_ins < cfg.blocks[exit_blk].end
            && fn->insts.data[exit_ins].op == IR_LABEL)
            exit_ins++;

        int nparams = inline_count_params(fn);
        SourceLoc loc = fn->loc;

        IRInstArray out;
        out.data = xmalloc((fn->insts.len + 16) * sizeof(IRInst));
        out.len = 0;
        out.cap = fn->insts.len + 16;

        for (size_t i = 0; i < fn->insts.len; i++) {
            if (i == (size_t)nparams) {
                opt_push_inst(&out, opt_make_inst(IR_ALLOCA, slot, -1, -1, 0,
                                                  cand_w, cand_u, cand_f, loc));
            }
            if (i == pre_ins) {
                IRInst ga = opt_make_inst(mem_global_is_tls(ir, cand_name) ? IR_GADDR_TLS : IR_GADDR,
                                          g_pre, -1, -1, 0, 8, 1, 0, loc);
                ga.call_name = xstrdup(cand_name);
                opt_push_inst(&out, ga);
                opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, v_init, g_pre, -1, 0,
                                                  cand_w, cand_u, cand_f, loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE, -1, slot, v_init, 0,
                                                  cand_w, cand_u, cand_f, loc));
            }
            if (i == exit_ins) {
                IRInst ga = opt_make_inst(mem_global_is_tls(ir, cand_name) ? IR_GADDR_TLS : IR_GADDR,
                                          g_exit, -1, -1, 0, 8, 1, 0, loc);
                ga.call_name = xstrdup(cand_name);
                opt_push_inst(&out, ga);
                opt_push_inst(&out, opt_make_inst(IR_LOAD, v_fin, slot, -1, 0,
                                                  cand_w, cand_u, cand_f, loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1, g_exit, v_fin, 0,
                                                  cand_w, cand_u, cand_f, loc));
            }
            IRInst in = fn->insts.data[i];
            int blk_i = -1;
            for (size_t bi = 0; bi < nb; bi++) {
                if (i >= cfg.blocks[bi].start && i < cfg.blocks[bi].end) {
                    blk_i = (int)bi; break;
                }
            }
            if (blk_i >= 0 && in_loop[blk_i]
                && (in.op == IR_LOAD_PTR || in.op == IR_STORE_PTR)) {
                MemKey k;
                mem_decompose_ptr(fn, udef, is_const, cval, in.a, &k);
                if (k.obj_kind == 1 && k.idx_v < 0 && k.off == 0
                    && k.gname && strcmp(k.gname, cand_name) == 0) {
                    if (in.op == IR_STORE_PTR && in.b >= 0 && in.b < nv
                        && def_cnt[in.b] > 1) {
                        IRValue snap = fn->next_value_id++;
                        opt_set_value_meta(fn, snap, cand_w, cand_u, cand_f);
                        opt_push_inst(&out, opt_make_inst(IR_COPY, snap, in.b, -1, 0,
                                                          cand_w, cand_u, cand_f, in.loc));
                        in.b = snap;
                    }
                    in.op = (in.op == IR_LOAD_PTR) ? IR_LOAD : IR_STORE;
                    in.a = slot;
                }
            }
            opt_push_inst(&out, in);
        }
        if (pre_ins == fn->insts.len) {
            IRInst ga = opt_make_inst(mem_global_is_tls(ir, cand_name) ? IR_GADDR_TLS : IR_GADDR,
                                      g_pre, -1, -1, 0, 8, 1, 0, loc);
            ga.call_name = xstrdup(cand_name);
            opt_push_inst(&out, ga);
            opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, v_init, g_pre, -1, 0,
                                              cand_w, cand_u, cand_f, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, slot, v_init, 0,
                                              cand_w, cand_u, cand_f, loc));
        }
        if (exit_ins == fn->insts.len) {
            IRInst ga = opt_make_inst(mem_global_is_tls(ir, cand_name) ? IR_GADDR_TLS : IR_GADDR,
                                      g_exit, -1, -1, 0, 8, 1, 0, loc);
            ga.call_name = xstrdup(cand_name);
            opt_push_inst(&out, ga);
            opt_push_inst(&out, opt_make_inst(IR_LOAD, v_fin, slot, -1, 0,
                                              cand_w, cand_u, cand_f, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1, g_exit, v_fin, 0,
                                              cand_w, cand_u, cand_f, loc));
        }

        free(fn->insts.data);
        fn->insts = out;
        promoted = 1;
    }

    for (int li = 0; li < nloops; li++) free(loops[li].blocks);
    free(loops);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    domtree_free(&dt);
    cfg_free(&cfg);
    return promoted;
}

/* Move IR_MOD(a,b) immediately after IR_DIV(a,b) (or vice versa) in the
 * same basic block when operands are unchanged and no side effects intervene,
 * so regalloc separates their homes and codegen fuses them into one div/idiv. */
static void opt_pair_divmod(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 2 || fn_has_nonlocal_cf(fn)) return;
    for (size_t i = 0; i + 2 < fn->insts.len; i++) {
        IRInst *d1 = &fn->insts.data[i];
        if ((d1->op != IR_DIV && d1->op != IR_MOD) || d1->is_float || d1->dst < 0)
            continue;
        IROpcode want = (d1->op == IR_DIV) ? IR_MOD : IR_DIV;
        for (size_t j = i + 1; j < fn->insts.len && j <= i + 12; j++) {
            IRInst *cur = &fn->insts.data[j];
            if (cur->op == IR_LABEL || cur->op == IR_BR || cur->op == IR_CBR
                || cur->op == IR_BR_TABLE || cur->op == IR_JMP_PTR
                || cur->op == IR_RETURN || cur->op == IR_CALL || cur->op == IR_ASM)
                break;
            if (cur->op == want && !cur->is_float && cur->dst >= 0
                && cur->a == d1->a && cur->b == d1->b
                && cur->width == d1->width && cur->is_unsigned == d1->is_unsigned) {
                if (j > i + 1) {
                    /* Safe to hoist cur to i+1 since none of i+1..j-1 reads cur->dst
                     * (cur is defined at j!) and none writes cur->a or cur->b. */
                    IRInst saved = *cur;
                    memmove(&fn->insts.data[i + 2], &fn->insts.data[i + 1],
                            (j - (i + 1)) * sizeof(IRInst));
                    fn->insts.data[i + 1] = saved;
                }
                i++;
                break;
            }
            if ((cur->dst == d1->a || cur->dst == d1->b) && !opt_op_vec_store(cur->op))
                break;
        }
    }
}

/* ================================================================== */
/* opt_iv_sr — Induction Variable Strength Reduction                  */
/*                                                                     */
/* Replaces non-SIB stride multiplications `sext(phi_i) * stride`     */
/* (e.g. struct stride 36, packed stride 7, shift >= 4) with an       */
/* auxiliary additive induction variable `phi_iv += step * stride`.   */
/* ================================================================== */

/* How many times the latch can run, or -1 if that is not obvious.
 * A width-4 induction variable compared in a block that dominates the
 * latch (`phi < bound` keeps us in the loop) gives a real ceiling, and
 * only when that variable itself cannot wrap before the test. */
static int64_t opt_loop_latch_trips(IRFunction *fn, const CFG *cfg, const DomTree *dt,
                                    const char *in_loop, int latch,
                                    int nv, const int *def_cnt, const int *udef,
                                    const char *is_const, const int64_t *cval) {
    if (latch < 0) return -1;
    int64_t best = -1;
    const CFGBlock *lb = &cfg->blocks[latch];
    for (size_t ii = lb->start; ii < lb->end; ii++) {
        const IRInst *cp = &fn->insts.data[ii];
        if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
        IRValue phi = cp->dst;
        if (def_cnt[phi] != 2 || opt_val_width(fn, phi) != 4 || opt_val_float(fn, phi))
            continue;
        IRValue inext = cp->a;
        if (inext < 0 || inext >= nv || udef[inext] < 0) continue;
        const IRInst *ad = &fn->insts.data[udef[inext]];
        if ((ad->op != IR_ADD && ad->op != IR_SUB) || ad->is_float || ad->width != 4)
            continue;
        int64_t step = 0;
        if (ad->a == phi && ad->b >= 0 && ad->b < nv && is_const[ad->b]
            && cval[ad->b] > 0 && cval[ad->b] <= 4096)
            step = (ad->op == IR_SUB) ? -cval[ad->b] : cval[ad->b];
        else if (ad->op == IR_ADD && ad->b == phi && ad->a >= 0 && ad->a < nv
                 && is_const[ad->a] && cval[ad->a] > 0 && cval[ad->a] <= 4096)
            step = cval[ad->a];
        if (step <= 0) continue;

        IRValue init_v = -1;
        for (size_t bi = 0; bi < cfg->num && init_v < 0; bi++) {
            if (in_loop[bi]) continue;
            for (size_t pi = cfg->blocks[bi].start; pi < cfg->blocks[bi].end; pi++) {
                const IRInst *pcp = &fn->insts.data[pi];
                if (pcp->op == IR_COPY && pcp->dst == phi && pcp->a >= 0 && pcp->a < nv) {
                    init_v = pcp->a;
                    break;
                }
            }
        }
        if (init_v < 0 || !is_const[init_v] || cval[init_v] < 0) continue;
        int64_t init = cval[init_v];

        for (size_t bi = 0; bi < cfg->num; bi++) {
            if (!in_loop[bi] || !domtree_dominates(dt, (int)bi, latch)) continue;
            for (size_t mi = cfg->blocks[bi].start; mi < cfg->blocks[bi].end; mi++) {
                const IRInst *m = &fn->insts.data[mi];
                if ((m->op != IR_LT && m->op != IR_GE) || m->is_float || m->width != 4)
                    continue;
                if (m->dst < 0 || m->dst >= nv) continue;
                IRValue lhs = m->a, rhs = m->b;
                for (int hop = 0; hop < 3; hop++) {
                    if (lhs < 0 || lhs >= nv || udef[lhs] < 0) break;
                    const IRInst *id = &fn->insts.data[udef[lhs]];
                    if (id->op != IR_COPY) break;
                    lhs = id->a;
                }
                if (lhs != phi || rhs < 0 || rhs >= nv || !is_const[rhs]) continue;
                int64_t bound = cval[rhs];
                if (!m->is_unsigned) {
                    if (bound <= init || bound > 0x7fffffffLL || init > 0x7fffffffLL)
                        continue;
                } else if (bound <= init || bound > 0xffffffffLL || init > 0xffffffffLL) {
                    continue;
                }
                /* The compare must be the condition that stays in the loop. */
                int stay_when_true = (m->op == IR_LT);
                int linked = 0;
                for (size_t cj = mi + 1; cj < cfg->blocks[bi].end && !linked; cj++) {
                    const IRInst *cbr = &fn->insts.data[cj];
                    if (cbr->op != IR_CBR || cbr->a != m->dst) continue;
                    int t = cfg_find_label(cfg, (int)cbr->imm);
                    int f = cfg_find_label(cfg, (int)cbr->b);
                    int t_in = t >= 0 && (size_t)t < cfg->num && in_loop[t];
                    int f_in = f >= 0 && (size_t)f < cfg->num && in_loop[f];
                    if (stay_when_true)
                        linked = t_in && !f_in;
                    else
                        linked = !t_in && f_in;
                }
                if (!linked) continue;
                /* k such that init + k*step < bound. */
                int64_t trips = (bound - init + step - 1) / step;
                int64_t last = init + (trips - 1) * step;
                int64_t lim = m->is_unsigned ? 0xffffffffLL : 0x7fffffffLL;
                if (trips <= 0 || last > lim) continue;
                if (best < 0 || trips < best) best = trips;
            }
        }
    }
    return best;
}

/* ================================================================== */
/* opt_licm_pure_call — O1: hoist loop-invariant pure calls           */
/*                                                                     */
/* gcc -O1 runs -ftree-loop-im with -fipa-pure-const: a call whose    */
/* callee is pure and whose arguments are loop-invariant moves to the */
/* preheader.  A call through a static function pointer that is       */
/* initialized to a function and never stored is converted to a       */
/* direct call in place even when args vary (so the call stays in the */
/* loop).  When the call result is only accumulated by integer        */
/* addition into a loop-carried sum, the trip count is a known        */
/* constant, the loop has a single exit edge, and no other            */
/* loop-defined value is live outside, replace the repeated add with  */
/* one multiply (mod 2^64) and bypass the now-useless loop.           */
/* ================================================================== */

static const IRFunction *licm_find_fn(const IRModule *ir, const char *name) {
    if (!ir || !name) return NULL;
    for (size_t i = 0; i < ir->functions.len; i++) {
        const IRFunction *f = &ir->functions.data[i];
        if (f->name && strcmp(f->name, name) == 0) return f;
    }
    return NULL;
}

/* Conservative purity: no stores, no calls, no asm, no nonlocal CF,
 * no volatile accesses.  Loads and arithmetic are fine. */
static int licm_fn_is_pure(const IRFunction *callee) {
    if (!callee || !callee->name) return 0;
    if (callee->needs_apply || callee->needs_apply_args || callee->is_naked)
        return 0;
    for (size_t i = 0; i < callee->insts.len; i++) {
        const IRInst *in = &callee->insts.data[i];
        if (in->is_volatile) return 0;
        switch (in->op) {
        case IR_STORE: case IR_STORE_PTR:
        case IR_CALL: case IR_ASM:
        case IR_LONGJMP: case IR_JMP_PTR:
        case IR_DYN_ALLOCA: case IR_STACK_SAVE: case IR_STACK_RESTORE:
            return 0;
        default:
            if (opt_op_vec_store(in->op)) return 0;
            break;
        }
    }
    return 1;
}

/* Resolve an indirect call_callee to a never-stored static function
 * pointer global's initializer.  Returns the target function name
 * (owned by the IRGlobal fixup / not to free), or NULL. */
static const char *licm_resolve_static_fp(const IRModule *ir, const IRFunction *fn,
                                          const int *udef, const char *is_const,
                                          const int64_t *cval, IRValue cal) {
    int nv = fn->next_value_id;
    if (cal < 0 || cal >= nv || !ir) return NULL;
    /* Peel COPY. */
    for (int hop = 0; hop < 4; hop++) {
        if (cal < 0 || cal >= nv || udef[cal] < 0) break;
        const IRInst *d = &fn->insts.data[udef[cal]];
        if (d->op != IR_COPY || d->a < 0) break;
        cal = d->a;
    }
    if (cal < 0 || cal >= nv || udef[cal] < 0) return NULL;
    const IRInst *ld = &fn->insts.data[udef[cal]];
    if (ld->op != IR_LOAD_PTR || ld->width != 8 || ld->is_volatile || ld->is_float)
        return NULL;
    MemKey mk;
    mem_decompose_ptr(fn, udef, is_const, cval, ld->a, &mk);
    if (mk.obj_kind != 1 || !mk.gname || mk.idx_v >= 0 || mk.off != 0)
        return NULL;
    const IRGlobal *g = NULL;
    for (size_t gi = 0; gi < ir->globals.len; gi++) {
        if (ir->globals.data[gi].name
            && strcmp(ir->globals.data[gi].name, mk.gname) == 0) {
            g = &ir->globals.data[gi];
            break;
        }
    }
    if (!g || !g->is_static || g->is_tls || g->is_weak || g->size != 8)
        return NULL;
    if (g->num_fixups != 1) return NULL;
    const GlobalFixup *fx = &g->fixups[0];
    if (fx->offset != 0 || fx->addend != 0 || fx->sub || !fx->sym) return NULL;
    if (!licm_find_fn(ir, fx->sym)) return NULL;

    /* No store to this global anywhere in the module. */
    for (size_t fi = 0; fi < ir->functions.len; fi++) {
        const IRFunction *f = &ir->functions.data[fi];
        int fnv = f->next_value_id;
        if (fnv <= 0) continue;
        int *fdef = xmalloc((size_t)fnv * sizeof(int));
        int *fudef = xmalloc((size_t)fnv * sizeof(int));
        char *fconst = xmalloc((size_t)fnv);
        int64_t *fcval = xmalloc((size_t)fnv * sizeof(int64_t));
        opt_build_def_counts(f, fdef, fudef, fconst, fcval);
        int bad = 0;
        for (size_t i = 0; i < f->insts.len && !bad; i++) {
            const IRInst *in = &f->insts.data[i];
            if (in->op != IR_STORE_PTR && in->op != IR_STORE) continue;
            MemKey sk;
            if (in->op == IR_STORE) {
                memset(&sk, 0, sizeof(sk));
                sk.obj_kind = 2;
                sk.base_v = in->a;
                sk.idx_v = -1;
            } else {
                mem_decompose_ptr(f, fudef, fconst, fcval, in->a, &sk);
            }
            if (sk.obj_kind == 1 && sk.gname && strcmp(sk.gname, g->name) == 0)
                bad = 1;
        }
        /* Address of the global must not escape: every GADDR use is a
         * LOAD_PTR (or COPY chain into one). */
        for (size_t i = 0; i < f->insts.len && !bad; i++) {
            const IRInst *ga = &f->insts.data[i];
            if ((ga->op != IR_GADDR && ga->op != IR_GADDR_TLS) || !ga->call_name
                || strcmp(ga->call_name, g->name) != 0)
                continue;
            if (ga->op == IR_GADDR_TLS) { bad = 1; break; }
            IRValue gv = ga->dst;
            if (gv < 0 || gv >= fnv) { bad = 1; break; }
            for (size_t u = 0; u < f->insts.len && !bad; u++) {
                const IRInst *un = &f->insts.data[u];
                if (un->op == IR_LABEL || un->op == IR_BR || un->op == IR_DBG_VALUE)
                    continue;
                int uses = 0;
                if (un->op != IR_ADDR && un->a == gv) uses = 1;
                if (un->op != IR_CBR && un->op != IR_CALL && un->op != IR_ASM
                    && un->b == gv) uses = 1;
                if ((un->op == IR_RETURN || un->op == IR_SELECT) && un->c == gv)
                    uses = 1;
                if (un->op == IR_RETURN && un->d == gv) uses = 1;
                if (un->op == IR_CALL && un->call_callee == gv) uses = 1;
                if (un->op == IR_CALL || un->op == IR_ASM) {
                    for (int k = 0; k < un->call_nargs; k++)
                        if (un->call_args[k] == gv) uses = 1;
                }
                if (!uses) continue;
                if (un->op == IR_LOAD_PTR && un->a == gv) continue;
                if (un->op == IR_COPY && un->a == gv) {
                    /* Allow COPY only if every use of the copy dst is LOAD_PTR. */
                    IRValue cv = un->dst;
                    for (size_t u2 = 0; u2 < f->insts.len; u2++) {
                        const IRInst *un2 = &f->insts.data[u2];
                        if (un2->op == IR_LABEL || un2->op == IR_BR
                            || un2->op == IR_DBG_VALUE) continue;
                        int u2uses = 0;
                        if (un2->op != IR_ADDR && un2->a == cv) u2uses = 1;
                        if (un2->op != IR_CBR && un2->op != IR_CALL && un2->op != IR_ASM
                            && un2->b == cv) u2uses = 1;
                        if (un2->op == IR_CALL && un2->call_callee == cv) u2uses = 1;
                        if (un2->op == IR_CALL || un2->op == IR_ASM) {
                            for (int k = 0; k < un2->call_nargs; k++)
                                if (un2->call_args[k] == cv) u2uses = 1;
                        }
                        if (!u2uses) continue;
                        if (!(un2->op == IR_LOAD_PTR && un2->a == cv)) {
                            bad = 1; break;
                        }
                    }
                    continue;
                }
                bad = 1;
            }
        }
        free(fdef); free(fudef); free(fconst); free(fcval);
        if (bad) return NULL;
    }
    return fx->sym;
}

/* opt_devirt_static_fp — O1: in-place devirtualization of calls through a
 * never-stored static function-pointer global, in or out of loops.
 * gcc -O1 turns `fp(...)` into a direct `call target` wherever the static
 * pointer is initialized to a function, never stored, and its address does
 * not escape.  Unlike the LICM pure-call pass this needs no loop, no purity
 * and no invariant arguments, and it never moves the call.  The now-dead
 * load of the pointer is removed by the following scalar DCE. */
static int opt_devirt_static_fp(IRModule *ir, IRFunction *fn) {
    if (!ir || !fn || fn->next_value_id <= 0 || fn->insts.len == 0)
        return 0;
    int has_indirect = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CALL && in->call_callee >= 0 && !in->is_volatile) {
            has_indirect = 1;
            break;
        }
    }
    if (!has_indirect) return 0;

    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *call = &fn->insts.data[i];
        if (call->op != IR_CALL || call->call_callee < 0 || call->is_volatile)
            continue;
        const char *resolved = licm_resolve_static_fp(
            ir, fn, udef, is_const, cval, call->call_callee);
        if (!resolved) continue;
        char *nn = xstrdup(resolved);
        if (call->call_name) free(call->call_name);
        call->call_name = nn;
        call->call_callee = -1;
        changed = 1;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* True if defining opcode is a pure value that can move with a call. */
static int licm_pure_hoist_op(IROpcode op) {
    return op == IR_CONST || op == IR_ADDR || op == IR_GADDR || op == IR_FADDR
        || op == IR_COPY || op == IR_ADD || op == IR_SUB || op == IR_MUL
        || op == IR_SEXT || op == IR_ZEXT || op == IR_TRUNC
        || op == IR_SHL || op == IR_SHR || op == IR_NEG || op == IR_BNOT
        || op == IR_BAND || op == IR_BOR || op == IR_BXOR;
}

/* v is usable from the preheader: already outside the loop, or defined in
 * the loop by a pure hoistable chain of ADDR/CONST/arith rooted outside. */
static int licm_val_can_preheader(const IRFunction *fn, const int *udef,
                                 const int *def_cnt, const char *def_in_loop,
                                 IRValue v, char *need_hoist, int depth) {
    int nv = fn->next_value_id;
    if (v < 0) return 1;
    if (v >= nv || depth > 12) return 0;
    if (!def_in_loop[v]) return 1;
    if (def_cnt[v] != 1 || udef[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[udef[v]];
    if (!licm_pure_hoist_op(d->op)) return 0;
    /* ADDR of an alloca defined outside the loop is invariant. */
    if (d->op == IR_ADDR) {
        if (d->a < 0 || d->a >= nv || def_in_loop[d->a]) return 0;
        if (need_hoist) need_hoist[udef[v]] = 1;
        return 1;
    }
    if (d->op == IR_CONST || d->op == IR_GADDR || d->op == IR_FADDR) {
        if (need_hoist) need_hoist[udef[v]] = 1;
        return 1;
    }
    if (d->a >= 0 && !licm_val_can_preheader(fn, udef, def_cnt, def_in_loop,
                                              d->a, need_hoist, depth + 1))
        return 0;
    if (d->op != IR_COPY && d->op != IR_NEG && d->op != IR_BNOT
        && d->op != IR_SEXT && d->op != IR_ZEXT && d->op != IR_TRUNC
        && d->op != IR_ADDR) {
        if (d->b >= 0 && !licm_val_can_preheader(fn, udef, def_cnt, def_in_loop,
                                                  d->b, need_hoist, depth + 1))
            return 0;
    }
    if (need_hoist) need_hoist[udef[v]] = 1;
    return 1;
}

/* Collect MemKeys of memory the pure callee may read through its
 * pointer parameters.  param_idx -> call_args mapping. */
static int licm_callee_load_keys(const IRFunction *callee, const IRFunction *caller,
                                 const int *cudef, const char *cis_const,
                                 const int64_t *ccval, const IRInst *call,
                                 MemKey *keys, int *nkeys, int max_keys) {
    *nkeys = 0;
    if (!callee || !call) return 0;
    int cnv = callee->next_value_id;
    if (cnv <= 0) return 1;
    /* Map PARAM imm -> SSA in callee. */
    IRValue *param_v = xmalloc((size_t)(call->call_nargs + 1) * sizeof(IRValue));
    for (int i = 0; i <= call->call_nargs; i++) param_v[i] = -1;
    int nparams = 0;
    for (size_t i = 0; i < callee->insts.len; i++) {
        const IRInst *in = &callee->insts.data[i];
        if (in->op == IR_PARAM && in->dst >= 0) {
            int idx = (int)in->imm;
            if (idx >= 0 && idx < call->call_nargs) {
                param_v[idx] = in->dst;
                if (idx + 1 > nparams) nparams = idx + 1;
            }
        }
    }
    int *cudef2 = xmalloc((size_t)cnv * sizeof(int));
    int *cdef = xmalloc((size_t)cnv * sizeof(int));
    char *cconst = xmalloc((size_t)cnv);
    int64_t *ccv = xmalloc((size_t)cnv * sizeof(int64_t));
    opt_build_def_counts(callee, cdef, cudef2, cconst, ccv);

    int ok = 1;
    for (size_t i = 0; i < callee->insts.len && ok; i++) {
        const IRInst *in = &callee->insts.data[i];
        if (in->op != IR_LOAD_PTR && in->op != IR_LOAD) continue;
        MemKey lk;
        if (in->op == IR_LOAD) {
            memset(&lk, 0, sizeof(lk));
            lk.obj_kind = 2;
            lk.base_v = in->a;
            lk.idx_v = -1;
        } else {
            mem_decompose_ptr(callee, cudef2, cconst, ccv, in->a, &lk);
        }
        /* Resolve alloca/param base to the matching call argument's object. */
        if (lk.obj_kind == 2 || lk.obj_kind == 0) {
            IRValue base = lk.base_v;
            /* Peel COPY in callee. */
            for (int hop = 0; hop < 4 && base >= 0 && base < cnv; hop++) {
                if (cudef2[base] < 0) break;
                const IRInst *d = &callee->insts.data[cudef2[base]];
                if (d->op != IR_COPY) break;
                base = d->a;
            }
            int pidx = -1;
            for (int p = 0; p < nparams; p++) {
                if (param_v[p] == base) { pidx = p; break; }
            }
            if (pidx < 0 || pidx >= call->call_nargs) {
                /* Load of callee-local alloca or unknown — reject to stay
                 * conservative (should not happen for pure leaf). */
                ok = 0;
                break;
            }
            IRValue arg = call->call_args[pidx];
            MemKey ak;
            mem_decompose_ptr(caller, cudef, cis_const, ccval, arg, &ak);
            ak.off += lk.off;
            if (lk.idx_v >= 0) {
                /* Indexed load through param: keep as may-alias whole object. */
                ak.idx_v = -1;
                ak.off = 0;
            }
            if (*nkeys >= max_keys) { ok = 0; break; }
            keys[(*nkeys)++] = ak;
        } else if (lk.obj_kind == 1) {
            if (*nkeys >= max_keys) { ok = 0; break; }
            keys[(*nkeys)++] = lk;
        } else {
            ok = 0;
        }
    }
    free(param_v); free(cudef2); free(cdef); free(cconst); free(ccv);
    return ok;
}

static int licm_loop_writes_keys(const IRModule *ir, const IRFunction *fn,
                                 const CFG *cfg, const char *in_loop,
                                 const int *udef, const char *is_const,
                                 const int64_t *cval,
                                 const MemKey *keys, int nkeys,
                                 size_t skip_call_idx) {
    size_t nb = cfg->num;
    for (size_t bi = 0; bi < nb; bi++) {
        if (!in_loop[bi]) continue;
        for (size_t ii = cfg->blocks[bi].start; ii < cfg->blocks[bi].end; ii++) {
            if (ii == skip_call_idx) continue;
            const IRInst *in = &fn->insts.data[ii];
            if (in->op == IR_CALL || in->op == IR_ASM) return 1;
            if (in->op != IR_STORE_PTR && in->op != IR_STORE) continue;
            MemKey sk;
            if (in->op == IR_STORE) {
                memset(&sk, 0, sizeof(sk));
                sk.obj_kind = 2;
                sk.base_v = in->a;
                sk.idx_v = -1;
            } else {
                mem_decompose_ptr(fn, udef, is_const, cval, in->a, &sk);
            }
            int sw = in->width > 0 ? in->width : 8;
            for (int k = 0; k < nkeys; k++) {
                int kw = 8;
                if (mem_alias(ir, &sk, sw, &keys[k], kw) != 0)
                    return 1;
            }
        }
    }
    return 0;
}

static int opt_licm_pure_call(IRModule *ir, IRFunction *fn) {
    if (!ir || !fn || fn->next_value_id <= 0 || fn->insts.len == 0)
        return 0;
    if (fn_has_nonlocal_cf(fn)) return 0;

    int total_changed = 0;
    for (int pass = 0; pass < 8; pass++) {
        int nv = fn->next_value_id;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 2) { cfg_free(&cfg); break; }
        DomTree dt;
        domtree_build_idom(&dt, &cfg);

        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        /* Collect natural loops. */
        NatLoop *loops = NULL;
        int nloops = 0;
        int *hdr_to_loop = xmalloc(nb * sizeof(int));
        for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
        int *stk = xmalloc(nb * sizeof(int));
        for (size_t bi = 0; bi < nb; bi++) {
            const CFGBlock *b = &cfg.blocks[bi];
            for (size_t si = 0; si < b->num_succs; si++) {
                int h = b->succs[si];
                if (h < 0 || (size_t)h >= nb) continue;
                if (!domtree_dominates(&dt, h, (int)bi)) continue;
                int li = hdr_to_loop[h];
                if (li < 0) {
                    loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                    li = nloops++;
                    loops[li].header = h;
                    loops[li].blocks = xmalloc(nb);
                    memset(loops[li].blocks, 0, nb);
                    loops[li].blocks[h] = 1;
                    loops[li].size = 1;
                    hdr_to_loop[h] = li;
                }
                size_t sp = 0;
                if (!loops[li].blocks[bi]) {
                    loops[li].blocks[bi] = 1;
                    loops[li].size++;
                    stk[sp++] = (int)bi;
                }
                while (sp > 0) {
                    int cur = stk[--sp];
                    const CFGBlock *cb = &cfg.blocks[cur];
                    for (size_t pi = 0; pi < cb->num_preds; pi++) {
                        int p = cb->preds[pi];
                        if (p < 0 || (size_t)p >= nb || loops[li].blocks[p])
                            continue;
                        if (!domtree_dominates(&dt, h, p)) continue;
                        loops[li].blocks[p] = 1;
                        loops[li].size++;
                        stk[sp++] = p;
                    }
                }
            }
        }
        free(stk);

        int pass_changed = 0;
        for (int li = 0; li < nloops && !pass_changed; li++) {
            int header = loops[li].header;
            char *in_loop = loops[li].blocks;
            /* Unique preheader: sole predecessor outside the loop. */
            int pre = -1, n_out = 0, latch = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb < 0 || (size_t)pb >= nb) continue;
                if (in_loop[pb]) {
                    latch = pb;
                    continue;
                }
                pre = pb;
                n_out++;
            }
            if (n_out != 1 || pre < 0) continue;

            char *def_in_loop = xmalloc((size_t)nv);
            memset(def_in_loop, 0, (size_t)nv);
            for (size_t bi = 0; bi < nb; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op))
                        def_in_loop[in->dst] = 1;
                    if (in->op == IR_CALL) {
                        if (in->b >= 0 && in->b < nv) def_in_loop[in->b] = 1;
                        if (in->c >= 0 && in->c < nv) def_in_loop[in->c] = 1;
                        if (in->d >= 0 && in->d < nv) def_in_loop[in->d] = 1;
                    }
                }
            }

            for (size_t bi = 0; bi < nb && !pass_changed; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ii = cfg.blocks[bi].start;
                     ii < cfg.blocks[bi].end && !pass_changed; ii++) {
                    IRInst *call = &fn->insts.data[ii];
                    if (call->op != IR_CALL) continue;
                    if (call->is_volatile) continue;

                    /* Devirtualize a never-stored static function pointer
                     * in place first.  This does not require purity,
                     * hoistable args, or a scalar result — gcc -O1 turns
                     * `fp(...)` into a direct call even when the call must
                     * stay in the loop (varying args / aggregate return). */
                    const char *cname = call->call_name;
                    int did_devirt = 0;
                    if (call->call_callee >= 0) {
                        const char *resolved = licm_resolve_static_fp(
                            ir, fn, udef, is_const, cval, call->call_callee);
                        if (!resolved) continue;
                        if (call->call_name) free(call->call_name);
                        call->call_name = xstrdup(resolved);
                        call->call_callee = -1;
                        cname = call->call_name;
                        did_devirt = 1;
                        pass_changed = 1;
                        total_changed = 1;
                    }
                    if (!cname) continue;

                    /* Optional LICM: only scalar integer/pointer results
                     * (or void) with a pure callee and invariant args. */
                    if (call->dst >= 0) {
                        if (opt_val_float(fn, call->dst) || opt_val_is_ld(fn, call->dst))
                            continue;
                        int w = call->width > 0 ? call->width : opt_val_width(fn, call->dst);
                        if (w != 4 && w != 8) continue;
                    }
                    /* Skip struct-return-through-pointer forms for hoist. */
                    if (call->dst < 0 && (call->a >= 0 || call->x87_pair || call->imm != 0))
                        continue;

                    const IRFunction *callee = licm_find_fn(ir, cname);
                    if (!callee || !licm_fn_is_pure(callee)) continue;

                    /* All args available in / hoistable to the preheader. */
                    char *need_hoist = xmalloc(fn->insts.len);
                    memset(need_hoist, 0, fn->insts.len);
                    int args_ok = 1;
                    for (int k = 0; k < call->call_nargs; k++) {
                        if (!licm_val_can_preheader(fn, udef, def_cnt, def_in_loop,
                                                     call->call_args[k],
                                                     need_hoist, 0)) {
                            args_ok = 0; break;
                        }
                    }
                    if (!args_ok) { free(need_hoist); continue; }

                    MemKey keys[16];
                    int nkeys = 0;
                    if (!licm_callee_load_keys(callee, fn, udef, is_const, cval,
                                               call, keys, &nkeys, 16)) {
                        free(need_hoist);
                        continue;
                    }
                    if (licm_loop_writes_keys(ir, fn, &cfg, in_loop, udef,
                                              is_const, cval, keys, nkeys, ii)) {
                        free(need_hoist);
                        continue;
                    }

                    /* ---- Commit: devirtualize + hoist (+ optional mul) ---- */

                    /* Snapshot for rollback if later steps fail mid-rebuild.
                     * We mutate carefully and only rebuild once at the end. */
                    IRValue call_dst = call->dst;
                    SourceLoc call_loc = call->loc;
                    int call_nargs = call->call_nargs;
                    int call_width = call->width;
                    int call_is_unsigned = call->is_unsigned;
                    int call_is_variadic = call->call_is_variadic;
                    int call_force_stack = call->force_stack;
                    int call_align16 = call->align16;

                    /* Clone args for the moved call. */
                    IRValue *args_copy = NULL;
                    unsigned char *aos_copy = NULL;
                    int *anb_copy = NULL;
                    if (call_nargs > 0 && call->call_args) {
                        args_copy = xmalloc((size_t)call_nargs * sizeof(IRValue));
                        memcpy(args_copy, call->call_args,
                               (size_t)call_nargs * sizeof(IRValue));
                        if (call->call_arg_on_stack) {
                            aos_copy = xmalloc((size_t)call_nargs);
                            memcpy(aos_copy, call->call_arg_on_stack,
                                   (size_t)call_nargs);
                        }
                        if (call->call_arg_nbytes) {
                            anb_copy = xmalloc((size_t)call_nargs * sizeof(int));
                            memcpy(anb_copy, call->call_arg_nbytes,
                                   (size_t)call_nargs * sizeof(int));
                        }
                    }

                    /* Analyze sum-accumulate + known trips for mul fold. */
                    int do_mul = 0;
                    int64_t trips = -1;
                    IRValue sum_phi = -1;
                    IRValue sum_init = -1;
                    size_t add_idx = (size_t)-1;
                    size_t sum_copy_idx = (size_t)-1;
                    int exit_label = -1;

                    if (call_dst >= 0 && latch >= 0) {
                        trips = opt_loop_latch_trips(fn, &cfg, &dt, in_loop, latch,
                                                     nv, def_cnt, udef, is_const, cval);
                        if (trips > 0 && trips <= 100000000LL) {
                            /* Find unique ADD of call_dst with a loop-carried phi. */
                            int n_uses = 0;
                            size_t use_i = 0;
                            for (size_t ui = 0; ui < fn->insts.len; ui++) {
                                const IRInst *u = &fn->insts.data[ui];
                                if (u->op == IR_LABEL || u->op == IR_BR
                                    || u->op == IR_DBG_VALUE) continue;
                                int uses = 0;
                                if (u->op != IR_ADDR && u->a == call_dst) uses = 1;
                                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                                    && u->b == call_dst) uses = 1;
                                if ((u->op == IR_RETURN || u->op == IR_SELECT)
                                    && u->c == call_dst) uses = 1;
                                if (u->op == IR_CALL && u->call_callee == call_dst)
                                    uses = 1;
                                if (u->op == IR_CALL || u->op == IR_ASM) {
                                    for (int k = 0; k < u->call_nargs; k++)
                                        if (u->call_args[k] == call_dst) uses = 1;
                                }
                                if (!uses) continue;
                                n_uses++;
                                use_i = ui;
                            }
                            if (n_uses == 1) {
                                IRInst *ad = &fn->insts.data[use_i];
                                if (ad->op == IR_ADD && !ad->is_float
                                    && ad->width == 8
                                    && (ad->a == call_dst || ad->b == call_dst)) {
                                    IRValue other = (ad->a == call_dst) ? ad->b : ad->a;
                                    if (other >= 0 && other < nv && def_cnt[other] >= 2
                                        && def_in_loop[other]) {
                                        /* other is sum phi; find latch COPY and
                                         * preheader init COPY. */
                                        sum_phi = other;
                                        add_idx = use_i;
                                        int found_latch_copy = 0;
                                        for (size_t ci = cfg.blocks[latch].start;
                                             ci < cfg.blocks[latch].end; ci++) {
                                            IRInst *cp = &fn->insts.data[ci];
                                            if (cp->op == IR_COPY && cp->dst == sum_phi
                                                && cp->a == ad->dst) {
                                                sum_copy_idx = ci;
                                                found_latch_copy = 1;
                                                break;
                                            }
                                        }
                                        /* Also accept COPY in same block after ADD. */
                                        if (!found_latch_copy) {
                                            for (size_t ci = use_i + 1;
                                                 ci < fn->insts.len; ci++) {
                                                IRInst *cp = &fn->insts.data[ci];
                                                if (cp->op == IR_LABEL || cp->op == IR_BR
                                                    || cp->op == IR_CBR) break;
                                                if (cp->op == IR_COPY && cp->dst == sum_phi
                                                    && cp->a == ad->dst) {
                                                    sum_copy_idx = ci;
                                                    found_latch_copy = 1;
                                                    break;
                                                }
                                            }
                                        }
                                        if (found_latch_copy) {
                                            for (size_t ci = cfg.blocks[pre].start;
                                                 ci < cfg.blocks[pre].end; ci++) {
                                                IRInst *cp = &fn->insts.data[ci];
                                                if (cp->op == IR_COPY && cp->dst == sum_phi
                                                    && cp->a >= 0 && cp->a < nv) {
                                                    sum_init = cp->a;
                                                    break;
                                                }
                                            }
                                        }
                                        if (sum_init >= 0) {
                                            /* Loop must have no other effects:
                                             * only IV ops, this call/add/copy,
                                             * fp load, consts, addrs, cmps, brs. */
                                            int effect_ok = 1;
                                            for (size_t bj = 0; bj < nb && effect_ok; bj++) {
                                                if (!in_loop[bj]) continue;
                                                for (size_t ji = cfg.blocks[bj].start;
                                                     ji < cfg.blocks[bj].end; ji++) {
                                                    if (ji == ii || ji == add_idx
                                                        || ji == sum_copy_idx)
                                                        continue;
                                                    const IRInst *jin = &fn->insts.data[ji];
                                                    IROpcode jo = jin->op;
                                                    if (jo == IR_LABEL || jo == IR_BR
                                                        || jo == IR_CBR || jo == IR_DBG_VALUE
                                                        || jo == IR_CONST || jo == IR_COPY
                                                        || jo == IR_ADD || jo == IR_SUB
                                                        || jo == IR_NEG
                                                        || jo == IR_EQ || jo == IR_NE
                                                        || jo == IR_LT || jo == IR_LE
                                                        || jo == IR_GT || jo == IR_GE
                                                        || jo == IR_ADDR || jo == IR_GADDR
                                                        || jo == IR_FADDR
                                                        || jo == IR_SEXT || jo == IR_ZEXT
                                                        || jo == IR_TRUNC)
                                                        continue;
                                                    if (jo == IR_LOAD_PTR || jo == IR_LOAD) {
                                                        /* Allow load of the static fp. */
                                                        MemKey lk;
                                                        mem_decompose_ptr(fn, udef, is_const,
                                                                          cval, jin->a, &lk);
                                                        if (lk.obj_kind == 1 && lk.gname
                                                            && did_devirt)
                                                            continue;
                                                    }
                                                    if (jo == IR_CALL || jo == IR_STORE
                                                        || jo == IR_STORE_PTR || jo == IR_ASM) {
                                                        effect_ok = 0; break;
                                                    }
                                                    effect_ok = 0;
                                                    break;
                                                }
                                            }
                                            /* Unique exit edge from the loop.
                                             * Require exactly one exit edge so a
                                             * break/early return (even to the same
                                             * label) cannot be folded as if every
                                             * latch trip always executed. */
                                            if (effect_ok) {
                                                int n_exits = 0;
                                                int ex_lab = -1;
                                                for (size_t bj = 0; bj < nb; bj++) {
                                                    if (!in_loop[bj]) continue;
                                                    for (size_t s = 0;
                                                         s < cfg.blocks[bj].num_succs; s++) {
                                                        int su = cfg.blocks[bj].succs[s];
                                                        if (su < 0 || (size_t)su >= nb)
                                                            continue;
                                                        if (in_loop[su]) continue;
                                                        /* Find label id of su. */
                                                        int lab = -1;
                                                        for (size_t li2 = cfg.blocks[su].start;
                                                             li2 < cfg.blocks[su].end; li2++) {
                                                            if (fn->insts.data[li2].op == IR_LABEL) {
                                                                lab = (int)fn->insts.data[li2].imm;
                                                                break;
                                                            }
                                                        }
                                                        if (lab < 0) { n_exits = 99; break; }
                                                        if (n_exits == 0) ex_lab = lab;
                                                        else if (ex_lab != lab) n_exits = 99;
                                                        n_exits++;
                                                    }
                                                }
                                                if (n_exits == 1 && ex_lab >= 0) {
                                                    /* Deleting the loop is only safe
                                                     * when every loop-defined value
                                                     * used outside is the folded sum.
                                                     * A second accumulator (t += 1)
                                                     * is live on exit and must keep
                                                     * the loop. */
                                                    int live_ok = 1;
                                                    for (size_t uj = 0;
                                                         uj < fn->insts.len && live_ok;
                                                         uj++) {
                                                        int uj_in = 0;
                                                        for (size_t bj = 0; bj < nb; bj++) {
                                                            if (!in_loop[bj]) continue;
                                                            if (uj >= cfg.blocks[bj].start
                                                                && uj < cfg.blocks[bj].end) {
                                                                uj_in = 1;
                                                                break;
                                                            }
                                                        }
                                                        if (uj_in) continue;
                                                        const IRInst *u = &fn->insts.data[uj];
                                                        if (u->op == IR_LABEL || u->op == IR_BR
                                                            || u->op == IR_DBG_VALUE)
                                                            continue;
                                                        for (IRValue vv = 0; vv < nv; vv++) {
                                                            if (!def_in_loop[vv]
                                                                || vv == sum_phi)
                                                                continue;
                                                            int uses = 0;
                                                            if (u->op != IR_ADDR
                                                                && u->a == vv)
                                                                uses = 1;
                                                            if (u->op != IR_CBR
                                                                && u->op != IR_CALL
                                                                && u->op != IR_ASM
                                                                && u->b == vv)
                                                                uses = 1;
                                                            if ((u->op == IR_RETURN
                                                                 || u->op == IR_SELECT)
                                                                && u->c == vv)
                                                                uses = 1;
                                                            if (u->op == IR_CALL
                                                                && u->call_callee == vv)
                                                                uses = 1;
                                                            if (u->op == IR_CALL
                                                                || u->op == IR_ASM) {
                                                                for (int k = 0;
                                                                     k < u->call_nargs; k++)
                                                                    if (u->call_args[k] == vv)
                                                                        uses = 1;
                                                            }
                                                            if (uses) {
                                                                live_ok = 0;
                                                                break;
                                                            }
                                                        }
                                                    }
                                                    if (live_ok) {
                                                        do_mul = 1;
                                                        exit_label = ex_lab;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    /* Build new instruction stream. */
                    size_t ins_pos = cfg.blocks[pre].end;
                    if (ins_pos > cfg.blocks[pre].start) {
                        IROpcode lop = fn->insts.data[ins_pos - 1].op;
                        if (lop == IR_BR || lop == IR_CBR || lop == IR_BR_TABLE
                            || lop == IR_JMP_PTR || lop == IR_RETURN)
                            ins_pos--;
                    }
                    while (ins_pos > cfg.blocks[pre].start) {
                        const IRInst *prev = &fn->insts.data[ins_pos - 1];
                        if (prev->op == IR_COPY && prev->dst >= 0 && prev->dst < nv
                            && def_in_loop[prev->dst])
                            ins_pos--;
                        else
                            break;
                    }

                    /* Values / insts to drop from the loop. */
                    char *drop = xmalloc(fn->insts.len);
                    memset(drop, 0, fn->insts.len);
                    drop[ii] = 1; /* old call */
                    for (size_t hi = 0; hi < fn->insts.len; hi++) {
                        if (need_hoist[hi]) drop[hi] = 1;
                    }
                    if (do_mul) {
                        if (add_idx != (size_t)-1) drop[add_idx] = 1;
                        if (sum_copy_idx != (size_t)-1) drop[sum_copy_idx] = 1;
                    }

                    /* Allocate new SSA for mul fold. */
                    IRValue v_trips = -1, v_mul = -1, v_newsum = -1;
                    if (do_mul) {
                        v_trips = fn->next_value_id++;
                        v_mul = fn->next_value_id++;
                        v_newsum = fn->next_value_id++;
                        opt_set_value_meta(fn, v_trips, 8, 1, 0);
                        opt_set_value_meta(fn, v_mul, 8, 1, 0);
                        opt_set_value_meta(fn, v_newsum, 8,
                                           opt_val_unsigned(fn, sum_phi), 0);
                    }

                    IRInstArray out;
                    memset(&out, 0, sizeof(out));
                    out.cap = fn->insts.len + 16;
                    out.data = xmalloc(out.cap * sizeof(IRInst));
                    out.len = 0;

                    for (size_t ji = 0; ji < ins_pos; ji++) {
                        if (drop[ji]) {
                            /* Hoisted deps are re-emitted below; only free
                             * aux for non-hoist drops here. */
                            if (!need_hoist[ji])
                                opt_free_inst_aux(&fn->insts.data[ji]);
                            continue;
                        }
                        /* Rewrite preheader COPY sum = init → will replace
                         * after inserting mul sequence; keep for now and
                         * patch below. */
                        opt_push_inst_p(&out, &fn->insts.data[ji]);
                    }

                    /* Hoist pure ADDR/CONST/arith deps in original order. */
                    for (size_t ji = 0; ji < fn->insts.len; ji++) {
                        if (!need_hoist[ji]) continue;
                        opt_push_inst_p(&out, &fn->insts.data[ji]);
                        /* Ownership of call_name etc. moved; clear so drop
                         * free is a no-op. */
                        fn->insts.data[ji].call_name = NULL;
                        fn->insts.data[ji].call_args = NULL;
                        fn->insts.data[ji].call_arg_on_stack = NULL;
                        fn->insts.data[ji].call_arg_nbytes = NULL;
                        fn->insts.data[ji].asm_constraints = NULL;
                        fn->insts.data[ji].asm_clobbers = NULL;
                    }

                    /* Insert hoisted (direct) call. */
                    {
                        IRInst nc;
                        memset(&nc, 0, sizeof(nc));
                        nc.op = IR_CALL;
                        nc.dst = call_dst;
                        nc.a = -1;
                        nc.b = -1;
                        nc.c = -1;
                        nc.d = -1;
                        nc.call_callee = -1;
                        nc.call_name = xstrdup(cname);
                        nc.call_nargs = call_nargs;
                        nc.call_args = args_copy;
                        nc.call_arg_on_stack = aos_copy;
                        nc.call_arg_nbytes = anb_copy;
                        nc.call_is_variadic = call_is_variadic;
                        nc.width = call_width;
                        nc.is_unsigned = call_is_unsigned;
                        nc.force_stack = call_force_stack;
                        nc.align16 = call_align16;
                        nc.loc = call_loc;
                        opt_push_inst(&out, nc);
                        /* args_copy ownership transferred */
                        args_copy = NULL;
                        aos_copy = NULL;
                        anb_copy = NULL;
                    }

                    if (do_mul) {
                        opt_push_inst(&out, opt_make_inst(IR_CONST, v_trips, -1, -1,
                                                          trips, 8, 1, 0, call_loc));
                        opt_push_inst(&out, opt_make_inst(IR_MUL, v_mul, call_dst, v_trips,
                                                          0, 8, 1, 0, call_loc));
                        opt_push_inst(&out, opt_make_inst(IR_ADD, v_newsum, sum_init, v_mul,
                                                          0, 8,
                                                          opt_val_unsigned(fn, sum_phi),
                                                          0, call_loc));
                        opt_push_inst(&out, opt_make_inst(IR_COPY, sum_phi, v_newsum, -1,
                                                          0, 8,
                                                          opt_val_unsigned(fn, sum_phi),
                                                          0, call_loc));
                        /* Bypass loop: branch to exit. */
                        {
                            IRInst br;
                            memset(&br, 0, sizeof(br));
                            br.op = IR_BR;
                            br.dst = -1;
                            br.a = -1;
                            br.b = -1;
                            br.c = -1;
                            br.d = -1;
                            br.call_callee = -1;
                            br.imm = exit_label;
                            br.loc = call_loc;
                            opt_push_inst(&out, br);
                        }
                        /* Skip the old preheader terminator and the entire
                         * loop body; keep non-loop instructions after the
                         * loop (including exit).  Mark loop blocks' insts
                         * as drop. */
                        for (size_t bj = 0; bj < nb; bj++) {
                            if (!in_loop[bj]) continue;
                            for (size_t ji = cfg.blocks[bj].start;
                                 ji < cfg.blocks[bj].end; ji++)
                                drop[ji] = 1;
                        }
                        /* Also drop the old preheader terminator that we
                         * replaced (was at original ins_pos). */
                        if (ins_pos < fn->insts.len) {
                            IROpcode top = fn->insts.data[ins_pos].op;
                            if (top == IR_BR || top == IR_CBR)
                                drop[ins_pos] = 1;
                        }
                        /* Drop the old preheader COPY sum = init if still
                         * present in `out` — we already emitted a new one.
                         * Patch: scan out for COPY sum_phi = sum_init and
                         * remove the first one that came from preheader. */
                        for (size_t oi = 0; oi < out.len; ) {
                            IRInst *o = &out.data[oi];
                            if (o->op == IR_COPY && o->dst == sum_phi
                                && o->a == sum_init) {
                                /* Remove this old init copy. */
                                opt_free_inst_aux(o);
                                memmove(&out.data[oi], &out.data[oi + 1],
                                        (out.len - oi - 1) * sizeof(IRInst));
                                out.len--;
                                break;
                            }
                            oi++;
                        }
                    }

                    /* Append remaining instructions. */
                    size_t start_rest = do_mul ? ins_pos : ins_pos;
                    if (!do_mul) {
                        /* Keep preheader terminator and everything else,
                         * skipping the old call. */
                        for (size_t ji = ins_pos; ji < fn->insts.len; ji++) {
                            if (drop[ji]) {
                                opt_free_inst_aux(&fn->insts.data[ji]);
                                continue;
                            }
                            opt_push_inst_p(&out, &fn->insts.data[ji]);
                        }
                    } else {
                        for (size_t ji = start_rest; ji < fn->insts.len; ji++) {
                            if (drop[ji]) {
                                opt_free_inst_aux(&fn->insts.data[ji]);
                                continue;
                            }
                            opt_push_inst_p(&out, &fn->insts.data[ji]);
                        }
                    }

                    /* Free the old call's aux if it was dropped without
                     * transferring (drop freed via opt_free_inst_aux).
                     * The original call's call_args were freed when we
                     * called opt_free_inst_aux on drop[ii] — but we also
                     * may have left call_name.  Clear dangling pointers on
                     * the old slot before freeing the array. */
                    free(fn->insts.data);
                    fn->insts = out;
                    free(drop);
                    free(need_hoist);
                    if (args_copy) free(args_copy);
                    if (aos_copy) free(aos_copy);
                    if (anb_copy) free(anb_copy);

                    pass_changed = 1;
                    total_changed = 1;
                }
            }
            free(def_in_loop);
        }

        for (int li = 0; li < nloops; li++) free(loops[li].blocks);
        free(loops);
        free(hdr_to_loop);
        free(def_cnt); free(udef); free(is_const); free(cval);
        domtree_free(&dt);
        cfg_free(&cfg);
        if (!pass_changed) break;
    }
    return total_changed;
}


static int opt_iv_sr(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    size_t nb = cfg.num;
    if (nb < 2) { cfg_free(&cfg); return 0; }

    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    /* Find natural loops grouped by header. */
    NatLoop *loops = NULL;
    int nloops = 0;
    int *hdr_to_loop = xmalloc(nb * sizeof(int));
    for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
    int *stk = xmalloc(nb * sizeof(int));
    for (size_t bi = 0; bi < nb; bi++) {
        const CFGBlock *b = &cfg.blocks[bi];
        for (size_t si = 0; si < b->num_succs; si++) {
            int h = b->succs[si];
            if (h < 0 || (size_t)h >= nb || !domtree_dominates(&dt, h, (int)bi)) continue;
            int li = hdr_to_loop[h];
            if (li < 0) {
                loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                li = nloops++;
                loops[li].header = h;
                loops[li].blocks = xmalloc(nb);
                memset(loops[li].blocks, 0, nb);
                loops[li].blocks[h] = 1;
                loops[li].size = 1;
                hdr_to_loop[h] = li;
            }
            size_t sp = 0;
            if (!loops[li].blocks[bi]) {
                loops[li].blocks[bi] = 1;
                loops[li].size++;
                stk[sp++] = (int)bi;
            }
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int pr = cfg.blocks[cur].preds[pi];
                    if (pr >= 0 && (size_t)pr < nb && !loops[li].blocks[pr]) {
                        loops[li].blocks[pr] = 1;
                        loops[li].size++;
                        stk[sp++] = pr;
                    }
                }
            }
        }
    }
    free(stk);
    free(hdr_to_loop);

    int total_changed = 0;
    for (int li = 0; li < nloops && !total_changed; li++) {
        int h = loops[li].header;
        const char *in_loop = loops[li].blocks;

        /* Require unique preheader `pre` (num_succs == 1) and unique latch `latch`
         * ending with `IR_BR hdr_lbl`. */
        int pre = -1, n_pre = 0, latch = -1, n_latch = 0;
        for (size_t pi = 0; pi < cfg.blocks[h].num_preds; pi++) {
            int p = cfg.blocks[h].preds[pi];
            if (p < 0 || (size_t)p >= nb) continue;
            if (in_loop[p]) { latch = p; n_latch++; }
            else            { pre = p; n_pre++; }
        }
        if (n_pre != 1 || n_latch != 1 || pre < 0 || latch < 0 || latch == h) continue;
        if (cfg.blocks[pre].num_succs != 1) continue;
        if (cfg.blocks[latch].end <= cfg.blocks[latch].start) continue;
        if (fn->insts.data[cfg.blocks[latch].end - 1].op != IR_BR) continue;
        /* Avoid increasing register pressure in loops with calls. */
        int has_call = 0;
        for (size_t bi = 0; bi < nb && !has_call; bi++) {
            if (!in_loop[bi]) continue;
            for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                if (fn->insts.data[ii].op == IR_CALL || fn->insts.data[ii].op == IR_ASM) {
                    has_call = 1; break;
                }
            }
        }
        if (has_call) continue;

        int64_t latch_trips = opt_loop_latch_trips(fn, &cfg, &dt, in_loop, latch,
                                                   nv, def_cnt, udef, is_const, cval);

        /* Identify basic signed-int induction variables updated in `latch`. */
        IRValue iv_phi = -1, iv_init = -1;
        int64_t iv_step = 0, iv_stride = 0;
        size_t iv_pre_pos = 0, iv_latch_pos = 0, iv_mul_pos = 0;
        int iv_w = 8;
        int iv_uns = 0;
        int iv_kind = 0; /* 0 = mul, 1 = unsigned running remainder */
        int64_t iv_mod = 0, iv_bias = 0;
        int found = 0;

        for (size_t ii = cfg.blocks[latch].start; ii < cfg.blocks[latch].end && !found; ii++) {
            const IRInst *cp = &fn->insts.data[ii];
            if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
            IRValue phi = cp->dst;
            if (def_cnt[phi] != 2 || opt_val_width(fn, phi) != 4
                || opt_val_float(fn, phi))
                continue;
            IRValue inext = cp->a;
            if (inext < 0 || inext >= nv || udef[inext] < 0) continue;
            const IRInst *ad = &fn->insts.data[udef[inext]];
            /* Unsigned wrap matches adding the step, so an unsigned index
             * (`for (unsigned i = ...)`) can be strength-reduced too. */
            if ((ad->op != IR_ADD && ad->op != IR_SUB) || ad->is_float
                || ad->width != 4)
                continue;
            int64_t step = 0;
            if (ad->a == phi && ad->b >= 0 && ad->b < nv && is_const[ad->b]
                && cval[ad->b] >= -64 && cval[ad->b] <= 64 && cval[ad->b] != 0)
                step = (ad->op == IR_SUB) ? -cval[ad->b] : cval[ad->b];
            else if (ad->op == IR_ADD && ad->b == phi && ad->a >= 0 && ad->a < nv
                     && is_const[ad->a] && cval[ad->a] >= -64 && cval[ad->a] <= 64
                     && cval[ad->a] != 0)
                step = cval[ad->a];
            else
                continue;

            /* Find matching init `phi = COPY init_v` in `pre`. */
            IRValue init_v = -1;
            size_t pre_cp = 0;
            for (size_t pi = cfg.blocks[pre].start; pi < cfg.blocks[pre].end; pi++) {
                const IRInst *pcp = &fn->insts.data[pi];
                if (pcp->op == IR_COPY && pcp->dst == phi && pcp->a >= 0 && pcp->a < nv) {
                    init_v = pcp->a;
                    pre_cp = pi;
                    break;
                }
            }
            if (init_v < 0) continue;

            /* Look for MUL(SEXT(phi), stride) with non-SIB stride (or SHL >= 4) inside L.
             * Sign-extension does not step by a constant across unsigned wrap,
             * so this form stays signed-only.  The 32-bit form below is fine. */
            for (size_t bi = 0; bi < nb && !found && !ad->is_unsigned; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t mi = cfg.blocks[bi].start; mi < cfg.blocks[bi].end; mi++) {
                    const IRInst *m = &fn->insts.data[mi];
                    if (m->is_float || m->width != 8 || m->dst < 0 || m->dst >= nv
                        || def_cnt[m->dst] != 1)
                        continue;
                    IRValue ev = -1;
                    int64_t stride = 0;
                    if (m->op == IR_MUL) {
                        if (m->b >= 0 && m->b < nv && is_const[m->b]
                            && cval[m->b] > 2 && cval[m->b] <= 4096
                            && cval[m->b] != 4 && cval[m->b] != 8) {
                            ev = m->a; stride = cval[m->b];
                        } else if (m->a >= 0 && m->a < nv && is_const[m->a]
                                   && cval[m->a] > 2 && cval[m->a] <= 4096
                                   && cval[m->a] != 4 && cval[m->a] != 8) {
                            ev = m->b; stride = cval[m->a];
                        }
                    } else if (m->op == IR_SHL && m->b >= 0 && m->b < nv
                               && is_const[m->b] && cval[m->b] >= 4 && cval[m->b] <= 12) {
                        ev = m->a; stride = (int64_t)1 << cval[m->b];
                    }
                    if (stride == 0 || ev < 0 || ev >= nv || udef[ev] < 0) continue;
                    const IRInst *ei = &fn->insts.data[udef[ev]];
                    if (ei->op != IR_SEXT || ei->imm != 4 || ei->width != 8 || ei->a != phi)
                        continue;
                    /* Ensure m is before latch's phi update if in latch. */
                    if (bi == (size_t)latch && mi >= ii) continue;

                    iv_phi = phi;
                    iv_init = init_v;
                    iv_step = step;
                    iv_stride = stride;
                    iv_pre_pos = pre_cp;
                    iv_latch_pos = ii;
                    iv_mul_pos = mi;
                    iv_w = 8;
                    iv_uns = 0;
                    found = 1;
                    break;
                }
            }
            /* 32-bit phi*K (K not a shift).  A parallel IV that adds K*step
             * replaces the multiply.  `i * 31 + 7` in a counted loop is the
             * shape this catches. */
            if (!found) {
                for (size_t bi = 0; bi < nb && !found; bi++) {
                    if (!in_loop[bi]) continue;
                    for (size_t mi = cfg.blocks[bi].start; mi < cfg.blocks[bi].end; mi++) {
                        const IRInst *m = &fn->insts.data[mi];
                        if (m->op != IR_MUL || m->is_float || m->width != 4
                            || m->dst < 0 || m->dst >= nv || def_cnt[m->dst] != 1)
                            continue;
                        IRValue ev = -1;
                        int64_t stride = 0;
                        if (m->b >= 0 && m->b < nv && is_const[m->b]
                            && cval[m->b] >= 3 && cval[m->b] <= 4096
                            && (cval[m->b] & (cval[m->b] - 1)) != 0) {
                            ev = m->a; stride = cval[m->b];
                        } else if (m->a >= 0 && m->a < nv && is_const[m->a]
                                   && cval[m->a] >= 3 && cval[m->a] <= 4096
                                   && (cval[m->a] & (cval[m->a] - 1)) != 0) {
                            ev = m->b; stride = cval[m->a];
                        }
                        if (stride == 0 || ev < 0) continue;
                        IRValue idx = ev;
                        for (int hop = 0; hop < 3 && idx != phi; hop++) {
                            if (idx < 0 || idx >= nv || udef[idx] < 0) break;
                            const IRInst *id = &fn->insts.data[udef[idx]];
                            if (id->op != IR_COPY) break;
                            idx = id->a;
                        }
                        if (idx != phi) continue;
                        if (bi == (size_t)latch && mi >= ii) continue;
                        int64_t inc = 0;
                        if (__builtin_mul_overflow(step, stride, &inc)) continue;
                        if (inc < -2147483647 - 1 || inc > 2147483647) continue;
                        iv_phi = phi;
                        iv_init = init_v;
                        iv_step = step;
                        iv_stride = stride;
                        iv_pre_pos = pre_cp;
                        iv_latch_pos = ii;
                        iv_mul_pos = mi;
                        iv_w = 4;
                        iv_uns = m->is_unsigned;
                        iv_kind = 0;
                        found = 1;
                        break;
                    }
                }
            }
            /* (iv + bias) % M, iv increases by a positive step smaller than M.
             * One compare and a conditional subtract replace the magic div. */
            if (!found && step > 0 && step < 4096) {
                for (size_t bi = 0; bi < nb && !found; bi++) {
                    if (!in_loop[bi]) continue;
                    for (size_t mi = cfg.blocks[bi].start; mi < cfg.blocks[bi].end; mi++) {
                        const IRInst *m = &fn->insts.data[mi];
                        if (m->op != IR_MOD || m->is_float || !m->is_unsigned
                            || m->width != 4 || m->dst < 0 || m->dst >= nv
                            || def_cnt[m->dst] != 1)
                            continue;
                        if (m->b < 0 || m->b >= nv || !is_const[m->b]) continue;
                        int64_t modn = cval[m->b];
                        if (modn <= step || modn > (1 << 20)) continue;
                        IRValue divd = m->a;
                        int64_t bias = 0;
                        if (divd >= 0 && divd < nv && udef[divd] >= 0) {
                            const IRInst *ad2 = &fn->insts.data[udef[divd]];
                            if (ad2->op == IR_ADD && !ad2->is_float && ad2->width == 4
                                && def_cnt[divd] == 1) {
                                if (ad2->b >= 0 && ad2->b < nv && is_const[ad2->b]) {
                                    bias = cval[ad2->b];
                                    divd = ad2->a;
                                } else if (ad2->a >= 0 && ad2->a < nv && is_const[ad2->a]) {
                                    bias = cval[ad2->a];
                                    divd = ad2->b;
                                }
                            }
                        }
                        for (int hop = 0; hop < 3 && divd != phi; hop++) {
                            if (divd < 0 || divd >= nv || udef[divd] < 0) break;
                            const IRInst *id = &fn->insts.data[udef[divd]];
                            if (id->op != IR_COPY) break;
                            divd = id->a;
                        }
                        if (divd != phi) continue;
                        if (bi == (size_t)latch && mi >= ii) continue;
                        /* (phi + n*step) mod 2^32 is not (phi + n*step) mod M
                         * once the add wraps, unless every iteration stays in range. */
                        if (latch_trips < 1 || !is_const[init_v] || cval[init_v] < 0)
                            continue;
                        {
                            int64_t start = cval[init_v];
                            int64_t nadd = latch_trips - 1;
                            if (start > 0xffffffffLL) continue;
                            if (nadd > 0 && nadd > (0xffffffffLL - start) / step)
                                continue;
                        }
                        iv_phi = phi;
                        iv_init = init_v;
                        iv_step = step;
                        iv_stride = step;
                        iv_pre_pos = pre_cp;
                        iv_latch_pos = ii;
                        iv_mul_pos = mi;
                        iv_w = 4;
                        iv_uns = 1;
                        iv_kind = 1;
                        iv_mod = modn;
                        iv_bias = bias;
                        found = 1;
                        break;
                    }
                }
            }
        }

        if (found) {
            (void)iv_phi;
            SourceLoc loc = fn->insts.data[iv_mul_pos].loc;
            IRValue phi_iv = fn->next_value_id++;
            IRValue e0 = fn->next_value_id++;
            IRValue c_str = fn->next_value_id++;
            IRValue iv0 = fn->next_value_id++;
            IRValue c_inc = fn->next_value_id++;
            IRValue iv_next = fn->next_value_id++;
            opt_set_value_meta(fn, phi_iv, iv_w, iv_uns, 0);
            opt_set_value_meta(fn, e0, iv_w, iv_uns, 0);
            opt_set_value_meta(fn, c_str, iv_w, iv_uns, 0);
            opt_set_value_meta(fn, iv0, iv_w, iv_uns, 0);
            opt_set_value_meta(fn, c_inc, iv_w, iv_uns, 0);
            opt_set_value_meta(fn, iv_next, iv_w, iv_uns, 0);

            IRValue r_ge = -1, r_sub = -1, r_sel = -1, r_biasv = -1, r_sum0 = -1;
            IRValue c_mod = -1;
            if (iv_kind == 1) {
                r_ge = fn->next_value_id++;
                r_sub = fn->next_value_id++;
                r_sel = fn->next_value_id++;
                r_biasv = fn->next_value_id++;
                r_sum0 = fn->next_value_id++;
                c_mod = fn->next_value_id++;
                opt_set_value_meta(fn, r_ge, 4, 1, 0);
                opt_set_value_meta(fn, r_sub, 4, 1, 0);
                opt_set_value_meta(fn, r_sel, 4, 1, 0);
                opt_set_value_meta(fn, r_biasv, 4, 1, 0);
                opt_set_value_meta(fn, r_sum0, 4, 1, 0);
                opt_set_value_meta(fn, c_mod, 4, 1, 0);
            }
            IRInstArray out;
            out.data = xmalloc((fn->insts.len + 24) * sizeof(IRInst));
            out.len = 0;
            out.cap = fn->insts.len + 24;

            for (size_t i = 0; i < fn->insts.len; i++) {
                if (i == iv_pre_pos && iv_kind == 0) {
                    IRValue mul_src = iv_init;
                    if (iv_w == 8) {
                        opt_push_inst(&out, opt_make_inst(IR_SEXT, e0, iv_init, -1, 4, 8, 0, 0, loc));
                        mul_src = e0;
                    }
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_str, -1, -1, iv_stride,
                                                      iv_w, iv_uns, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_MUL, iv0, mul_src, c_str, 0,
                                                      iv_w, iv_uns, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_iv, iv0, -1, 0,
                                                      iv_w, iv_uns, 0, loc));
                }
                if (i == iv_pre_pos && iv_kind == 1) {
                    IRValue base_v = iv_init;
                    if (iv_bias != 0) {
                        opt_push_inst(&out, opt_make_inst(IR_CONST, r_biasv, -1, -1,
                                                          iv_bias, 4, 1, 0, loc));
                        opt_push_inst(&out, opt_make_inst(IR_ADD, r_sum0, iv_init, r_biasv,
                                                          0, 4, 1, 0, loc));
                        base_v = r_sum0;
                    }
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_str, -1, -1, iv_mod,
                                                      4, 1, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_MOD, iv0, base_v, c_str, 0,
                                                      4, 1, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_iv, iv0, -1, 0,
                                                      4, 1, 0, loc));
                }
                if (i == iv_latch_pos && iv_kind == 0) {
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_inc, -1, -1,
                                                      iv_step * iv_stride, iv_w, iv_uns, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_ADD, iv_next, phi_iv, c_inc, 0,
                                                      iv_w, iv_uns, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_iv, iv_next, -1, 0,
                                                      iv_w, iv_uns, 0, loc));
                }
                if (i == iv_latch_pos && iv_kind == 1) {
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_inc, -1, -1,
                                                      iv_step, 4, 1, 0, loc));
                    /* Fresh modulus SSA so the compare sees one CONST def. */
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_mod, -1, -1,
                                                      iv_mod, 4, 1, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_ADD, iv_next, phi_iv, c_inc,
                                                      0, 4, 1, 0, loc));
                    IRInst ge = opt_make_inst(IR_GE, r_ge, iv_next, c_mod, 0, 4, 1, 0, loc);
                    opt_push_inst(&out, ge);
                    opt_push_inst(&out, opt_make_inst(IR_SUB, r_sub, iv_next, c_mod,
                                                      0, 4, 1, 0, loc));
                    IRInst sel = opt_make_inst(IR_SELECT, r_sel, r_sub, iv_next,
                                               0, 4, 1, 0, loc);
                    sel.c = r_ge;
                    opt_push_inst(&out, sel);
                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_iv, r_sel, -1,
                                                      0, 4, 1, 0, loc));
                }
                if (i == iv_mul_pos) {
                    IRInst rep = opt_make_inst(IR_COPY, fn->insts.data[i].dst, phi_iv, -1,
                                               0, iv_w, iv_uns, 0, loc);
                    opt_push_inst(&out, rep);
                } else {
                    opt_push_inst(&out, fn->insts.data[i]);
                }
            }

            free(fn->insts.data);
            fn->insts = out;
            total_changed = 1;
        }
    }

    for (int li = 0; li < nloops; li++) free(loops[li].blocks);
    free(loops);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    domtree_free(&dt);
    cfg_free(&cfg);
    return total_changed;
}

/* ================================================================== */
/* opt_loop_rotate — Bottom-tested loop rotation                      */
/*                                                                     */
/* Duplicates a small pure loop-header condition into each backedge   */
/* latch so the hot loop ends with a single conditional branch        */
/* (`cmp; jl body`) instead of top-test `jge exit` + bottom `jmp hdr`.*/
/* ================================================================== */

static int rotate_hdr_op_pure(IROpcode op) {
    switch (op) {
    case IR_CONST: case IR_COPY:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_ADD: case IR_SUB: case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_FCMP:
        return 1;
    default:
        return 0;
    }
}

static int opt_loop_rotate(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    int total_changed = 0;
    for (int pass = 0; pass < 8; pass++) {
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 2) { cfg_free(&cfg); break; }

        DomTree dt;
        domtree_build_idom(&dt, &cfg);

        nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        opt_build_def_counts(fn, def_cnt, NULL, NULL, NULL);

        /* Collect natural loops grouped by header. */
        NatLoop *loops = NULL;
        int nloops = 0;
        int *hdr_to_loop = xmalloc(nb * sizeof(int));
        for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
        int *stk = xmalloc(nb * sizeof(int));
        for (size_t bi = 0; bi < nb; bi++) {
            const CFGBlock *b = &cfg.blocks[bi];
            for (size_t si = 0; si < b->num_succs; si++) {
                int h = b->succs[si];
                if (h < 0 || (size_t)h >= nb || !domtree_dominates(&dt, h, (int)bi)) continue;
                int li = hdr_to_loop[h];
                if (li < 0) {
                    loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                    li = nloops++;
                    loops[li].header = h;
                    loops[li].blocks = xmalloc(nb);
                    memset(loops[li].blocks, 0, nb);
                    loops[li].blocks[h] = 1;
                    loops[li].size = 1;
                    hdr_to_loop[h] = li;
                }
                size_t sp = 0;
                if (!loops[li].blocks[bi]) {
                    loops[li].blocks[bi] = 1;
                    loops[li].size++;
                    stk[sp++] = (int)bi;
                }
                while (sp > 0) {
                    int cur = stk[--sp];
                    for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                        int pr = cfg.blocks[cur].preds[pi];
                        if (pr >= 0 && (size_t)pr < nb && !loops[li].blocks[pr]) {
                            loops[li].blocks[pr] = 1;
                            loops[li].size++;
                            stk[sp++] = pr;
                        }
                    }
                }
            }
        }
        free(stk);
        free(hdr_to_loop);

        int pass_changed = 0;
        for (int li = 0; li < nloops && !pass_changed; li++) {
            int h = loops[li].header;
            const char *in_loop = loops[li].blocks;
            const CFGBlock *hb = &cfg.blocks[h];
            if (hb->end <= hb->start + 1) continue;
            if (fn->insts.data[hb->start].op != IR_LABEL) continue;
            int hdr_lbl = (int)fn->insts.data[hb->start].imm;
            const IRInst *cbr = &fn->insts.data[hb->end - 1];
            if (cbr->op != IR_CBR) continue;
            /* Debug markers sit in the header under -g and must not push a
             * loop over the size limit that the same loop clears without -g. */
            {
                size_t nreal = 0;
                for (size_t ii = hb->start; ii < hb->end; ii++)
                    if (fn->insts.data[ii].op != IR_DBG_VALUE) nreal++;
                if (nreal > 10) continue;
            }

            int t_blk = cfg_find_label(&cfg, (int)cbr->imm);
            int f_blk = cfg_find_label(&cfg, cbr->b);
            if (t_blk < 0 || f_blk < 0 || t_blk == f_blk) continue;
            int t_in = in_loop[t_blk] ? 1 : 0;
            int f_in = in_loop[f_blk] ? 1 : 0;
            if (t_in == f_in) continue; /* need 1 body succ and 1 exit succ */
            int body_blk = t_in ? t_blk : f_blk;
            if (body_blk == h) continue; /* already bottom-tested single-block loop */
            /* Body must have an explicit IR_LABEL (which it does since CBR targets it). */
            if (cfg.blocks[body_blk].start >= cfg.blocks[body_blk].end
                || fn->insts.data[cfg.blocks[body_blk].start].op != IR_LABEL)
                continue;

            /* Every header instruction between LABEL and CBR must be pure,
             * single-def, and unused outside the header. */
            char *hdr_def = xmalloc((size_t)nv);
            memset(hdr_def, 0, (size_t)nv);
            int hdr_ok = 1;
            for (size_t ii = hb->start + 1; ii < hb->end - 1; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_DBG_VALUE) continue;
                if ((!rotate_hdr_op_pure(in->op)
                     && !(in->op == IR_LOAD_PTR && !in->is_volatile))
                    || in->dst < 0 || in->dst >= nv
                    || def_cnt[in->dst] != 1) {
                    hdr_ok = 0; break;
                }
                hdr_def[in->dst] = 1;
            }
            if (hdr_ok) {
                for (size_t ii = 0; ii < fn->insts.len && hdr_ok; ii++) {
                    if (ii >= hb->start && ii < hb->end) continue;
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                        continue;
                    if (in->op != IR_ADDR && in->a >= 0 && in->a < nv && hdr_def[in->a])
                        hdr_ok = 0;
                    if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                        && in->b >= 0 && in->b < nv && hdr_def[in->b])
                        hdr_ok = 0;
                    if (in->op == IR_RETURN) {
                        if (in->c >= 0 && in->c < nv && hdr_def[in->c]) hdr_ok = 0;
                        if (in->d >= 0 && in->d < nv && hdr_def[in->d]) hdr_ok = 0;
                    }
                    if (in->op == IR_CALL || in->op == IR_ASM) {
                        if (in->op == IR_CALL && in->call_callee >= 0
                            && in->call_callee < nv && hdr_def[in->call_callee])
                            hdr_ok = 0;
                        for (int k = 0; k < in->call_nargs; k++) {
                            IRValue av = in->call_args[k];
                            if (av >= 0 && av < nv && hdr_def[av]) hdr_ok = 0;
                        }
                    }
                }
            }
            free(hdr_def);
            if (!hdr_ok) continue;

            /* Every backedge predecessor of `h` must end with `IR_BR hdr_lbl`. */
            int n_latches = 0, latches_ok = 1;
            for (size_t pi = 0; pi < hb->num_preds; pi++) {
                int p = hb->preds[pi];
                if (p < 0 || (size_t)p >= nb || !in_loop[p]) continue;
                if (p == h || cfg.blocks[p].end <= cfg.blocks[p].start) {
                    latches_ok = 0; break;
                }
                const IRInst *last = &fn->insts.data[cfg.blocks[p].end - 1];
                if (last->op != IR_BR || (int)last->imm != hdr_lbl) {
                    latches_ok = 0; break;
                }
                n_latches++;
            }
            if (!latches_ok || n_latches == 0 || n_latches > 4) continue;

            /* Mark every latch's final IR_BR index to replace with cloned header. */
            char *replace_br = xmalloc(fn->insts.len);
            memset(replace_br, 0, fn->insts.len);
            for (size_t pi = 0; pi < hb->num_preds; pi++) {
                int p = hb->preds[pi];
                if (p >= 0 && (size_t)p < nb && in_loop[p])
                    replace_br[cfg.blocks[p].end - 1] = 1;
            }

            /* Rebuild instruction array replacing each latch BR with a cloned
             * copy of the header condition + CBR. */
            IRInstArray out;
            out.data = xmalloc((fn->insts.len + (size_t)n_latches * (hb->end - hb->start))
                               * sizeof(IRInst));
            out.len = 0;
            out.cap = fn->insts.len + (size_t)n_latches * (hb->end - hb->start);

            IRValue *vmap = xmalloc((size_t)nv * sizeof(IRValue));
            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                if (!replace_br[ii]) {
                    opt_push_inst(&out, fn->insts.data[ii]);
                    continue;
                }
                for (int v = 0; v < nv; v++) vmap[v] = v;
                for (size_t hi = hb->start + 1; hi < hb->end - 1; hi++) {
                    const IRInst *hin = &fn->insts.data[hi];
                    if (hin->op == IR_DBG_VALUE) continue;
                    IRValue nd = fn->next_value_id++;
                    vmap[hin->dst] = nd;
                    opt_set_value_meta(fn, nd, opt_val_width(fn, hin->dst),
                                       opt_val_unsigned(fn, hin->dst),
                                       opt_val_float(fn, hin->dst));
                }
                for (size_t hi = hb->start + 1; hi < hb->end; hi++) {
                    IRInst hin = fn->insts.data[hi];
                    if (hin.op == IR_DBG_VALUE) continue;
                    if (hin.op == IR_CBR) {
                        if (hin.a >= 0 && hin.a < nv) hin.a = vmap[hin.a];
                    } else {
                        if (hin.dst >= 0 && hin.dst < nv) hin.dst = vmap[hin.dst];
                        if (hin.a >= 0 && hin.a < nv) hin.a = vmap[hin.a];
                        if (hin.b >= 0 && hin.b < nv) hin.b = vmap[hin.b];
                    }
                    hin.call_name = NULL; hin.call_args = NULL;
                    hin.call_arg_on_stack = NULL; hin.call_arg_nbytes = NULL;
                    hin.asm_constraints = NULL; hin.asm_clobbers = NULL;
                    opt_push_inst(&out, hin);
                }
            }

            free(vmap);
            free(replace_br);
            free(fn->insts.data);
            fn->insts = out;
            pass_changed = 1;
            total_changed = 1;
        }

        free(def_cnt);
        for (int li = 0; li < nloops; li++) free(loops[li].blocks);
        free(loops);
        domtree_free(&dt);
        cfg_free(&cfg);
        if (!pass_changed) break;
    }

    return total_changed;
}

/* If the loop preheader is `iv = C0; if (iv < N) body; else exit` with
 * N const and C0 < N, the empty check is dead — replace with BR body
 * (gcc -O1 often emits an entry jmp into a rotated test). */
static int opt_skip_known_trip(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn_has_nonlocal_cf(fn)) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t i = 0; i + 2 < fn->insts.len && !changed; i++) {
        IRInst *cbr = &fn->insts.data[i];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv || udef[cbr->a] < 0)
            continue;
        IRInst *cmp = &fn->insts.data[udef[cbr->a]];
        if (cmp->is_float) continue;
        if (cmp->a < 0 || cmp->a >= nv || cmp->b < 0 || cmp->b >= nv) continue;

        if (cmp->op == IR_LT) {
            if (!is_const[cmp->b]) continue;
            int64_t lim = cval[cmp->b];
            if (lim <= 0) continue;
            IRValue iv = cmp->a;
            /* iv must be known const C0 via unique reaching COPY/CONST. */
            int64_t init = -1;
            if (is_const[iv]) init = cval[iv];
            else if (udef[iv] >= 0 && def_cnt[iv] == 1) {
                const IRInst *d = &fn->insts.data[udef[iv]];
                if (d->op == IR_CONST) init = d->imm;
                else if (d->op == IR_COPY && d->a >= 0 && d->a < nv && is_const[d->a])
                    init = cval[d->a];
            }
            /* Also accept multi-def iv if a COPY of 0 appears just before cmp in
             * the same straight-line prefix (preheader). */
            if (init < 0) {
                for (size_t j = i; j > 0; ) {
                    j--;
                    const IRInst *d = &fn->insts.data[j];
                    if (d->op == IR_LABEL || d->op == IR_BR || d->op == IR_CBR) break;
                    if (d->op == IR_COPY && d->dst == iv && d->a >= 0 && d->a < nv
                        && is_const[d->a]) { init = cval[d->a]; break; }
                    if (d->op == IR_CONST && d->dst == iv) { init = d->imm; break; }
                }
            }
            if (init < 0 || init >= lim) continue;
            /* True edge is body (imm), false is exit (b) for LT iv,N when
             * unsigned/signed both treat init<lim as taken. */
            cbr->op = IR_BR;
            cbr->a = -1;
            cbr->b = -1;
            /* keep imm = true/body target */
            changed = 1;
            continue;
        }

        /* GE/GT entry guard with IV reset in this block (count-up do-while
         * preheader): init < lim makes GE false / GT false → take false edge
         * (body).  Require an in-block CONST/COPY of the IV so a sole while
         * header exit is not deleted. */
        if (cmp->op == IR_GE || cmp->op == IR_GT) {
            if (!is_const[cmp->b]) continue;
            int64_t lim = cval[cmp->b];
            IRValue iv = cmp->a;
            int64_t init = -1;
            int in_block = 0;
            for (size_t j = i; j > 0; ) {
                j--;
                const IRInst *d = &fn->insts.data[j];
                if (d->op == IR_LABEL || d->op == IR_BR || d->op == IR_CBR) break;
                if (d->op == IR_COPY && d->dst == iv && d->a >= 0 && d->a < nv
                    && is_const[d->a]) {
                    init = cval[d->a]; in_block = 1; break;
                }
                if (d->op == IR_CONST && d->dst == iv) {
                    init = d->imm; in_block = 1; break;
                }
            }
            if (!in_block || init < 0) continue;
            int always_false = 0;
            if (cmp->op == IR_GE && init < lim) always_false = 1;
            if (cmp->op == IR_GT && init <= lim) always_false = 1;
            if (!always_false) continue;
            int ft = (int)cbr->b;
            cbr->imm = ft;
            cbr->op = IR_BR;
            cbr->a = -1;
            cbr->b = -1;
            changed = 1;
            continue;
        }

        /* Integer EQ/NE with a known-const IV vs known limit in a
         * preheader: fold a provably-false entry EQ (or true NE) so the
         * duplicated latch test is the only exit (agg_copy i==256 at i=0). */
        if (cmp->op == IR_EQ || cmp->op == IR_NE) {
            int64_t lim = 0, init = -1;
            IRValue iv = -1;
            if (is_const[cmp->b] && !is_const[cmp->a]) {
                lim = cval[cmp->b]; iv = cmp->a;
            } else if (is_const[cmp->a] && !is_const[cmp->b]) {
                lim = cval[cmp->a]; iv = cmp->b;
            }
            if (iv >= 0 && iv < nv) {
                if (is_const[iv]) init = cval[iv];
                else if (udef[iv] >= 0 && def_cnt[iv] == 1) {
                    const IRInst *d = &fn->insts.data[udef[iv]];
                    if (d->op == IR_CONST) init = d->imm;
                    else if (d->op == IR_COPY && d->a >= 0 && d->a < nv
                             && is_const[d->a])
                        init = cval[d->a];
                }
                if (init < 0) {
                    for (size_t j = i; j > 0; ) {
                        j--;
                        const IRInst *d = &fn->insts.data[j];
                        if (d->op == IR_LABEL || d->op == IR_BR || d->op == IR_CBR)
                            break;
                        if (d->op == IR_COPY && d->dst == iv && d->a >= 0
                            && d->a < nv && is_const[d->a]) {
                            init = cval[d->a]; break;
                        }
                        if (d->op == IR_CONST && d->dst == iv) {
                            init = d->imm; break;
                        }
                    }
                }
                if (init >= 0 && init != lim) {
                    /* Prove unequal. EQ → take false edge; NE → true edge. */
                    if (cmp->op == IR_EQ) {
                        int ft = (int)cbr->b;
                        cbr->imm = ft;
                    }
                    cbr->op = IR_BR;
                    cbr->a = -1;
                    cbr->b = -1;
                    changed = 1;
                    continue;
                }
            }
        }

        /* EQ/NE of ptr vs end in a preheader: if the compare is provably
         * unequal and this block is outside the loop (not a latch/header
         * test), fold the entry guard to the loop body (gcc do-while).
         * EQ true-edge exits; NE true-edge enters the body. */
        if (cmp->op != IR_NE && cmp->op != IR_EQ) continue;
        int cmp_is_eq = (cmp->op == IR_EQ);
        IRValue lhs = cmp->a, rhs = cmp->b;
        /* Resolve rhs to ADD(base, positive_const) or CONST. */
        if (udef[rhs] < 0) continue;
        const IRInst *rd = &fn->insts.data[udef[rhs]];
        IRValue rbase = -1;
        int64_t roff = 0;
        int rhs_ok = 0;
        if (rd->op == IR_ADD && !rd->is_float) {
            if (rd->b >= 0 && rd->b < nv && is_const[rd->b] && cval[rd->b] != 0) {
                rbase = rd->a; roff = cval[rd->b]; rhs_ok = 1;
            } else if (rd->a >= 0 && rd->a < nv && is_const[rd->a] && cval[rd->a] != 0) {
                rbase = rd->b; roff = cval[rd->a]; rhs_ok = 1;
            }
        } else if (rd->op == IR_CONST && rd->imm != 0) {
            rhs_ok = 1; roff = rd->imm;
        }
        if (!rhs_ok) continue;
        (void)roff;
        /* lhs reaching def in the same straight-line preheader: COPY of rbase
         * or same GADDR/CONST as rbase → lhs starts equal to base, != end. */
        IRValue lsrc = -1;
        for (size_t j = i; j > 0; ) {
            j--;
            const IRInst *d = &fn->insts.data[j];
            if (d->op == IR_LABEL || d->op == IR_BR || d->op == IR_CBR) break;
            if (d->dst != lhs) continue;
            if (d->op == IR_COPY) { lsrc = d->a; break; }
            if (d->op == IR_GADDR || d->op == IR_CONST) { lsrc = d->dst; break; }
            break;
        }
        int prove_ne = 0;
        /* 1 = lhs redefined in this block to the proven base (safe to fold
         * even inside a loop header — each entry resets the pointer).
         * 0 = proved via live-in lhs == end-base; refuse if inside. */
        int from_redef = 0;
        /* end = lhs + nonzero, and lhs has not been stepped in this
         * straight-line block before the compare. */
        if (rbase >= 0 && rbase == lhs && roff != 0) {
            int stepped = 0;
            for (size_t j = i; j > 0; ) {
                j--;
                const IRInst *d = &fn->insts.data[j];
                if (d->op == IR_LABEL || d->op == IR_BR || d->op == IR_CBR) break;
                if (d->dst == lhs && d->op != IR_COPY) { stepped = 1; break; }
                if (d->op == IR_COPY && d->dst == lhs && d->a >= 0 && d->a < nv
                    && udef[d->a] >= 0) {
                    const IRInst *sd = &fn->insts.data[udef[d->a]];
                    if (sd->op == IR_ADD && (sd->a == lhs || sd->b == lhs)) {
                        stepped = 1; break;
                    }
                }
            }
            if (!stepped) {
                prove_ne = 1;
                /* COPY/GADDR of lhs in this block resets the pointer each
                 * entry — safe inside a loop header (agg_copy outer). */
                if (lsrc >= 0) from_redef = 1;
            }
        }
        if (!prove_ne && lsrc < 0) continue;
        /* In-block COPY/GADDR of the end-base makes the proof apply on every
         * entry to this block (including loop headers that reset the ptr). */
        if (rbase >= 0 && lsrc == rbase) {
            prove_ne = 1; from_redef = 1;
        } else if (lsrc >= 0 && rbase >= 0 && udef[lsrc] >= 0 && udef[rbase] >= 0) {
            const IRInst *ld = &fn->insts.data[udef[lsrc]];
            const IRInst *bd = &fn->insts.data[udef[rbase]];
            if (ld->op == IR_GADDR && bd->op == IR_GADDR
                && ld->call_name && bd->call_name
                && strcmp(ld->call_name, bd->call_name) == 0) {
                prove_ne = 1; from_redef = 1;
            } else if (ld->op == IR_COPY && ld->a == rbase) {
                prove_ne = 1; from_redef = 1;
            }
        }
        if (!prove_ne) continue;
        /* Only fold a live-in guard that sits outside the loop.  A header
         * exit test proved only from the initial value would become an
         * infinite loop once the IV reaches the limit.  In-block redefs
         * (ptr = &buf each outer iter) are safe inside. */
        if (from_redef) {
            /* Fall through to fold without the inside check. */
        } else {
            CFG cfg;
            cfg_build(&cfg, &fn->insts);
            DomTree dt;
            domtree_build_idom(&dt, &cfg);
            int bb = -1;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (i >= cfg.blocks[bi].start && i < cfg.blocks[bi].end) {
                    bb = (int)bi; break;
                }
            }
            int inside = 0;
            if (bb >= 0) {
                for (size_t bi = 0; bi < cfg.num && !inside; bi++) {
                    const CFGBlock *b = &cfg.blocks[bi];
                    for (size_t si = 0; si < b->num_succs; si++) {
                        int h = b->succs[si];
                        if (h < 0 || (size_t)h >= cfg.num) continue;
                        if (!domtree_dominates(&dt, h, (int)bi)) continue;
                        /* natural loop header h, latch bi.  Mark if bb is
                         * the header or reachable backward from latch
                         * without leaving... conservative: if bb==h or bb==bi
                         * or bb is between.  Use predecessor walk. */
                        if (bb == h || bb == (int)bi) { inside = 1; break; }
                        /* walk preds from latch within loop */
                        char *mark = xmalloc(cfg.num);
                        memset(mark, 0, cfg.num);
                        int *stk = xmalloc(cfg.num * sizeof(int));
                        size_t sp = 0;
                        mark[h] = 1;
                        if (!mark[bi]) { mark[bi] = 1; stk[sp++] = (int)bi; }
                        while (sp) {
                            int cur = stk[--sp];
                            const CFGBlock *cb = &cfg.blocks[cur];
                            for (size_t pi = 0; pi < cb->num_preds; pi++) {
                                int pr = cb->preds[pi];
                                if (pr >= 0 && (size_t)pr < cfg.num && !mark[pr]) {
                                    mark[pr] = 1;
                                    stk[sp++] = pr;
                                }
                            }
                        }
                        if (mark[bb]) inside = 1;
                        free(mark); free(stk);
                        if (inside) break;
                    }
                }
            }
            domtree_free(&dt);
            cfg_free(&cfg);
            if (inside) continue;
        }
        if (cmp_is_eq) {
            int ft = cbr->b;
            cbr->imm = ft;
        }
        cbr->op = IR_BR;
        cbr->a = -1;
        cbr->b = -1;
        changed = 1;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* ================================================================== */
/* opt_loop_unroll2 — 2x unrolling of small counted bottom-tested     */
/* single-block inner loops                                           */
/* ================================================================== */

static int opt_loop_unroll2(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    int total_changed = 0;
    /* Track labels we already created as unrolled/remainder loops so we
     * never unroll the same loop twice. */
    int orig_max_lbl = fn->next_label_id;

    for (int pass = 0; pass < 6; pass++) {
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 2) { cfg_free(&cfg); break; }

        nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        int pass_changed = 0;
        for (size_t bi = 0; bi < nb && !pass_changed; bi++) {
            const CFGBlock *blk = &cfg.blocks[bi];
            size_t blen = 0;
            for (size_t ii = blk->start; ii < blk->end; ii++)
                if (fn->insts.data[ii].op != IR_DBG_VALUE) blen++;
            if (blen < 4 || blen > 52) continue;
            if (fn->insts.data[blk->start].op != IR_LABEL) continue;
            int body_lbl = (int)fn->insts.data[blk->start].imm;
            if (body_lbl >= orig_max_lbl) continue; /* already unrolled/rem */

            const IRInst *cbr = &fn->insts.data[blk->end - 1];
            if (cbr->op != IR_CBR) continue;
            if ((int)cbr->imm != body_lbl) continue; /* require true-edge back to self */
            int exit_lbl = cbr->b;
            if (exit_lbl == body_lbl) continue;

            /* Condition must be single-def `c = LT(phi_i, limit)` in this block. */
            IRValue cond_v = cbr->a;
            if (cond_v < 0 || cond_v >= nv || udef[cond_v] < 0) continue;
            size_t cond_i = (size_t)udef[cond_v];
            if (cond_i <= blk->start || cond_i >= blk->end - 1) continue;
            const IRInst *cmp = &fn->insts.data[cond_i];
            if (cmp->op != IR_LT || cmp->is_float || cmp->width != 4) continue;
            IRValue phi_i = cmp->a;
            IRValue limit = cmp->b;
            int cmp_uns = cmp->is_unsigned ? 1 : 0;
            if (phi_i < 0 || phi_i >= nv || limit < 0 || limit >= nv) continue;
            if (def_cnt[phi_i] < 2 || opt_val_width(fn, phi_i) != 4
                || opt_val_float(fn, phi_i))
                continue;

            /* Scan block: reject calls/asm/vectors/allocas, find phi_i update,
             * and collect single-def values defined in the block. */
            int body_ok = 1;
            int phi_i_defs = 0;
            size_t phi_i_upd_idx = 0;
            IRValue i_next_v = -1;
            int64_t step = 0;
            char *def_in_blk = xmalloc((size_t)nv);
            memset(def_in_blk, 0, (size_t)nv);

            for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_CALL || in->op == IR_ASM || in->op == IR_ALLOCA
                    || in->op == IR_DYN_ALLOCA || in->op == IR_LONGJMP
                    || in->op == IR_LADDR || in->op == IR_JMP_PTR
                    || in->op == IR_RETURN || in->op == IR_BR
                    || in->op == IR_CBR || in->op == IR_BR_TABLE
                    || opt_op_vec_store(in->op) || in->is_volatile) {
                    body_ok = 0; break;
                }
                if (in->dst >= 0 && in->dst < nv) {
                    def_in_blk[in->dst] = 1;
                    if (in->dst == phi_i) {
                        phi_i_defs++;
                        phi_i_upd_idx = ii;
                        if (in->op != IR_COPY) { body_ok = 0; break; }
                        i_next_v = in->a;
                    }
                }
                if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv)
                    def_in_blk[in->c] = 1;
            }
            if (!body_ok || phi_i_defs != 1 || (!is_const[limit] && def_in_blk[limit])
                || i_next_v < 0 || i_next_v >= nv || udef[i_next_v] < 0) {
                free(def_in_blk);
                continue;
            }
            /* Check i_next = ADD(phi_i, CONST step) with 1 <= step <= 16. */
            const IRInst *inc = &fn->insts.data[udef[i_next_v]];
            if (inc->op != IR_ADD || inc->is_float || inc->width != 4) {
                free(def_in_blk);
                continue;
            }
            if (inc->a == phi_i && inc->b >= 0 && inc->b < nv && is_const[inc->b]
                && cval[inc->b] >= 1 && cval[inc->b] <= 16)
                step = cval[inc->b];
            else if (inc->b == phi_i && inc->a >= 0 && inc->a < nv && is_const[inc->a]
                     && cval[inc->a] >= 1 && cval[inc->a] <= 16)
                step = cval[inc->a];
            else {
                free(def_in_blk);
                continue;
            }
            /* phi_i update must precede the loop condition `cmp`. */
            if (phi_i_upd_idx >= cond_i) {
                free(def_in_blk);
                continue;
            }
            /* Verify NO single-def value defined in this block is used outside it. */
            for (size_t ii = 0; ii < fn->insts.len && body_ok; ii++) {
                if (ii >= blk->start && ii < blk->end) continue;
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                    continue;
                if (in->op != IR_ADDR && in->a >= 0 && in->a < nv
                    && def_in_blk[in->a] && def_cnt[in->a] == 1)
                    body_ok = 0;
                if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                    && in->b >= 0 && in->b < nv
                    && def_in_blk[in->b] && def_cnt[in->b] == 1)
                    body_ok = 0;
                if (in->op == IR_RETURN) {
                    if (in->c >= 0 && in->c < nv && def_in_blk[in->c] && def_cnt[in->c] == 1)
                        body_ok = 0;
                    if (in->d >= 0 && in->d < nv && def_in_blk[in->d] && def_cnt[in->d] == 1)
                        body_ok = 0;
                }
                if (in->op == IR_CALL || in->op == IR_ASM) {
                    if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv
                        && def_in_blk[in->call_callee] && def_cnt[in->call_callee] == 1)
                        body_ok = 0;
                    for (int k = 0; k < in->call_nargs; k++) {
                        IRValue av = in->call_args[k];
                        if (av >= 0 && av < nv && def_in_blk[av] && def_cnt[av] == 1)
                            body_ok = 0;
                    }
                }
            }
            if (!body_ok) {
                free(def_in_blk);
                continue;
            }
            /* Require a constant trip of at least 8 steps.  A 4x unroll of a
             * 7-iteration loop puts the body's source line on several PCs;
             * a debugger breaks only the first, so `continue` never lands on
             * the later iterations.  Longer counted loops, and every loop
             * whose limit is not a constant, still unroll. */
            int limit_is_const = is_const[limit];
            if (limit_is_const) {
                if (cmp_uns) {
                    if ((uint64_t)(uint32_t)cval[limit] < (uint64_t)(8 * step)) {
                        free(def_in_blk); continue;
                    }
                } else {
                    if (cval[limit] < 8 * step) {
                        free(def_in_blk); continue;
                    }
                }
            }
            /* Verify instructions between phi_i_upd_idx and cond_i are only
             * COPYs (other phi updates) or pure cmp prep (not reading phi_i's
             * pre-update value). */
            size_t body_end = cond_i;
            /* Back up body_end past any CONST solely feeding cond_i. */
            if (body_end > blk->start + 1
                && fn->insts.data[body_end - 1].op == IR_CONST
                && (fn->insts.data[body_end - 1].dst == cmp->a
                    || fn->insts.data[body_end - 1].dst == cmp->b))
                body_end--;
            if (body_end <= phi_i_upd_idx) {
                free(def_in_blk); continue;
            }

            /* Skip unrolling loops with high register pressure (many
             * loop-carried phis or many memory ops): unrolling doubles live
             * ranges and spills loop-carried values on 10-GP-reg x86-64. */
            int factor = 2;
            {
                int n_phis_blk = 0, body_memops = 0, body_stores = 0;
                int gp_memops = 0, ld_memops = 0;
                for (size_t ii = blk->start + 1; ii < body_end; ii++) {
                    const IRInst *bi_in = &fn->insts.data[ii];
                    if (bi_in->op == IR_COPY && bi_in->dst >= 0 && bi_in->dst < nv
                        && def_cnt[bi_in->dst] >= 2)
                        n_phis_blk++;
                    if (bi_in->op == IR_LOAD_PTR || bi_in->op == IR_STORE_PTR
                        || bi_in->op == IR_LOAD || bi_in->op == IR_STORE) {
                        body_memops++;
                        if (bi_in->op == IR_STORE_PTR || bi_in->op == IR_STORE)
                            body_stores++;
                        int is_ld_op = (bi_in->width == 16
                                        && ((bi_in->dst >= 0 && opt_val_is_ld(fn, bi_in->dst))
                                            || (bi_in->b >= 0 && opt_val_is_ld(fn, bi_in->b))));
                        if (is_ld_op) ld_memops++;
                        else gp_memops++;
                    }
                }
                if (n_phis_blk >= 5
                    || (body_memops >= 6 && !(body_memops <= 8 && body_stores <= 1
                                              && n_phis_blk <= 1 && blen <= 52))) {
                    free(def_in_blk); continue;
                }
                /* LD-only loops: do not unroll.  Multi-slot x87 residency
                 * across the backedge beats an unrolled spill storm, and
                 * matches gcc -O1's single-iteration shape for ldouble. */
                if (ld_memops > 0 && gp_memops == 0) {
                    free(def_in_blk); continue;
                }
                /* After mem2reg, LD locals are SSA phis (no ld_memops).  Skip
                 * unrolling when the body is dominated by long-double arith. */
                {
                    int ld_arith = 0, other = 0;
                    for (size_t ii = blk->start + 1; ii < body_end; ii++) {
                        const IRInst *bi = &fn->insts.data[ii];
                        if (bi->op == IR_FADD || bi->op == IR_FSUB
                            || bi->op == IR_FMUL || bi->op == IR_FDIV
                            || bi->op == IR_SITOFP || bi->op == IR_FPTOSI) {
                            if ((bi->dst >= 0 && opt_val_is_ld(fn, bi->dst))
                                || (bi->a >= 0 && opt_val_is_ld(fn, bi->a))
                                || (bi->b >= 0 && opt_val_is_ld(fn, bi->b)))
                                ld_arith++;
                            else
                                other++;
                        }
                    }
                    if (ld_arith > 0 && ld_arith >= other && n_phis_blk <= 4) {
                        free(def_in_blk); continue;
                    }
                }
                if (blen <= 24 && n_phis_blk <= 2 && body_memops <= 3) {
                    if (!limit_is_const || cval[limit] >= (g_opt_o2_mode ? 8 : 4) * step)
                        factor = g_opt_o2_mode ? 8 : 4;
                }
            }
            int64_t span = (int64_t)(factor - 1) * step;

            /* Build unrolled 2x/4x loop + remainder loop! */
            int body2_lbl = fn->next_label_id++;
            int rem_chk_lbl = fn->next_label_id++;
            int rem_lbl = fn->next_label_id++;
            int guard2_lbl = fn->next_label_id++;
            SourceLoc loc = cbr->loc;

            IRValue c_step = fn->next_value_id++;
            IRValue limit2 = fn->next_value_id++;
            IRValue c_enter = fn->next_value_id++;
            IRValue c_back2 = fn->next_value_id++;
            IRValue c_rem = fn->next_value_id++;
            opt_set_value_meta(fn, c_step, 4, cmp_uns, 0);
            opt_set_value_meta(fn, limit2, 4, cmp_uns, 0);
            opt_set_value_meta(fn, c_enter, 4, 0, 0);
            opt_set_value_meta(fn, c_back2, 4, 0, 0);
            opt_set_value_meta(fn, c_rem, 4, 0, 0);

            IRInstArray out;
            out.cap = fn->insts.len + blen * (size_t)(factor + 1) + 24;
            out.len = 0;
            out.data = xmalloc(out.cap * sizeof(IRInst));

            /* 1. Everything before this loop block. */
            for (size_t ii = 0; ii < blk->start; ii++)
                opt_push_inst(&out, fn->insts.data[ii]);

            /* 2. Entry at body_lbl: guard for unrolled loop -> body2_lbl or rem_lbl. */
            opt_push_inst(&out, fn->insts.data[blk->start]); /* IR_LABEL body_lbl */
            IRValue lim_use = limit;
            if (limit_is_const) {
                lim_use = fn->next_value_id++;
                opt_set_value_meta(fn, lim_use, 4, cmp_uns, 0);
                opt_push_inst(&out, opt_make_inst(IR_CONST, lim_use, -1, -1,
                                                  cval[limit], 4, cmp_uns, 0, loc));
            }
            opt_push_inst(&out, opt_make_inst(IR_CONST, c_step, -1, -1, span, 4, cmp_uns, 0, loc));
            if (!limit_is_const) {
                IRValue c_ok = fn->next_value_id++;
                opt_set_value_meta(fn, c_ok, 4, 0, 0);
                /* Ensure limit - span cannot underflow (limit > span). */
                opt_push_inst(&out, opt_make_inst(IR_GT, c_ok, lim_use, c_step, 0, 4, cmp_uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_CBR, -1, c_ok, rem_lbl, guard2_lbl, 0, 0, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, guard2_lbl, 0, 0, 0, loc));
            }
            opt_push_inst(&out, opt_make_inst(IR_SUB, limit2, lim_use, c_step, 0, 4, cmp_uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LT, c_enter, phi_i, limit2, 0, 4, cmp_uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CBR, -1, c_enter, rem_lbl, body2_lbl, 0, 0, 0, loc));

            /* 3. Unrolled loop body at body2_lbl.
             * Forward single-update loop phis across copies 0..factor-1 so
             * opt_dist_gep folds a[phi_i + k*step] and phi_i updates fold to
             * phi_i + factor*step. */
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, body2_lbl, 0, 0, 0, loc));
            int *blk_phi_cnt = xmalloc((size_t)nv * sizeof(int));
            size_t *blk_phi_pos = xmalloc((size_t)nv * sizeof(size_t));
            memset(blk_phi_cnt, 0, (size_t)nv * sizeof(int));
            for (size_t ii = blk->start + 1; ii < body_end; ii++) {
                const IRInst *orig = &fn->insts.data[ii];
                if (orig->op == IR_COPY && orig->dst >= 0 && orig->dst < nv
                    && def_cnt[orig->dst] > 1) {
                    blk_phi_cnt[orig->dst]++;
                    blk_phi_pos[orig->dst] = ii;
                }
            }
            /* Only forward phis that are updated once in body and not read
             * after their update within body. */
            char *fwd_phi = xmalloc((size_t)nv);
            memset(fwd_phi, 0, (size_t)nv);
            for (int v = 0; v < nv; v++) {
                if (blk_phi_cnt[v] != 1) continue;
                int ok = 1;
                for (size_t ii = blk_phi_pos[v] + 1; ii < body_end; ii++) {
                    const IRInst *u = &fn->insts.data[ii];
                    if (u->a == v || u->b == v) { ok = 0; break; }
                }
                if (ok) fwd_phi[v] = 1;
            }
            IRValue *phi_after0 = xmalloc((size_t)nv * sizeof(IRValue));
            for (int v = 0; v < nv; v++) phi_after0[v] = v;

            IRValue *vmap = xmalloc((size_t)nv * sizeof(IRValue));
            for (int copy_k = 0; copy_k < factor; copy_k++) {
                for (int v = 0; v < nv; v++) vmap[v] = (copy_k > 0) ? phi_after0[v] : v;
                for (size_t ii = blk->start + 1; ii < body_end; ii++) {
                    const IRInst *orig = &fn->insts.data[ii];
                    if (orig->op == IR_DBG_VALUE) continue;
                    if (orig->dst >= 0 && orig->dst < nv && def_cnt[orig->dst] == 1) {
                        IRValue nd = fn->next_value_id++;
                        vmap[orig->dst] = nd;
                        opt_set_value_meta(fn, nd, opt_val_width(fn, orig->dst),
                                           opt_val_unsigned(fn, orig->dst),
                                           opt_val_float(fn, orig->dst));
                    }
                    if (ir_op_with_overflow(orig->op) && orig->c >= 0 && orig->c < nv
                        && def_cnt[orig->c] == 1) {
                        IRValue nc = fn->next_value_id++;
                        vmap[orig->c] = nc;
                        opt_set_value_meta(fn, nc, opt_val_width(fn, orig->c),
                                           opt_val_unsigned(fn, orig->c),
                                           opt_val_float(fn, orig->c));
                    }
                }
                for (size_t ii = blk->start + 1; ii < body_end; ii++) {
                    IRInst ci = fn->insts.data[ii];
                    if (ci.op == IR_DBG_VALUE) continue;
                    int is_fwd_copy = (ci.op == IR_COPY && ci.dst >= 0 && ci.dst < nv
                                       && fwd_phi[ci.dst]);
                    IRValue orig_dst = ci.dst;
                    if (ci.op != IR_ADDR && ci.a >= 0 && ci.a < nv) ci.a = vmap[ci.a];
                    if (ci.b >= 0 && ci.b < nv) ci.b = vmap[ci.b];
                    if (is_fwd_copy && copy_k + 1 < factor) {
                        /* Record forwarded value for next copy; skip dead COPY. */
                        phi_after0[orig_dst] = ci.a;
                        continue;
                    }
                    if (ci.dst >= 0 && ci.dst < nv)
                        ci.dst = is_fwd_copy ? orig_dst : vmap[ci.dst];
                    if (ir_op_with_overflow(ci.op) && ci.c >= 0 && ci.c < nv)
                        ci.c = vmap[ci.c];
                    if (ci.call_name) ci.call_name = xstrdup(ci.call_name);
                    ci.call_args = NULL; ci.call_arg_on_stack = NULL;
                    ci.call_arg_nbytes = NULL; ci.asm_constraints = NULL;
                    ci.asm_clobbers = NULL;
                    opt_push_inst(&out, ci);
                }
            }
            free(vmap);
            free(phi_after0);
            free(fwd_phi);
            free(blk_phi_cnt);
            free(blk_phi_pos);
            opt_push_inst(&out, opt_make_inst(IR_LT, c_back2, phi_i, limit2, 0, 4, cmp_uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CBR, -1, c_back2, rem_chk_lbl, body2_lbl, 0, 0, 0, loc));

            /* 4. Check if 1 remainder iteration is needed. */
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, rem_chk_lbl, 0, 0, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LT, c_rem, phi_i, lim_use, 0, 4, cmp_uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CBR, -1, c_rem, exit_lbl, rem_lbl, 0, 0, 0, loc));

            /* 5. Original 1x loop as remainder at rem_lbl. */
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, rem_lbl, 0, 0, 0, loc));
            for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++)
                opt_push_inst(&out, fn->insts.data[ii]);
            IRInst rem_cbr = fn->insts.data[blk->end - 1];
            rem_cbr.imm = rem_lbl;
            opt_push_inst(&out, rem_cbr);

            /* 6. Everything after this loop block. */
            for (size_t ii = blk->end; ii < fn->insts.len; ii++)
                opt_push_inst(&out, fn->insts.data[ii]);

            free(fn->insts.data);
            fn->insts = out;
            free(def_in_blk);
            pass_changed = 1;
            total_changed = 1;
        }

        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        cfg_free(&cfg);
        if (!pass_changed) break;
    }

    return total_changed;
}

/* ================================================================== */
/* opt_loop_vectorize4 — vectorize a simple integer MAC loop          */
/*                                                                    */
/* Recognize the canonical counted loop                               */
/*                                                                    */
/*   dst[j] += invariant * src[j];                                    */
/*                                                                    */
/* when j starts at zero and the constant trip count is a multiple of */
/* four.  The IR vector operators already operate on arbitrary pointer */
/* operands, so the transformation only needs a temporary four-lane   */
/* broadcast of the invariant.  This is deliberately a small generic  */
/* loop idiom, rather than a benchmark-specific rewrite.              */
/* ================================================================== */
typedef struct VecPtrAffine {
    int base_v;             /* rooted IR_GADDR/IR_ADDR value */
    int64_t coeff;          /* bytes per induction-variable increment */
    int64_t disp;           /* constant byte displacement */
    int valid;
} VecPtrAffine;

static int vec_ptr_affine(const IRFunction *fn, const int *udef,
                          const char *is_const, const int64_t *cval,
                          IRValue v, IRValue phi, int depth,
                          VecPtrAffine *out) {
    if (!out || depth > 24 || v < 0 || v >= fn->next_value_id) return 0;
    memset(out, 0, sizeof(*out));
    out->base_v = -1;
    if (is_const[v]) {
        out->valid = 1;
        out->disp = cval[v];
        return 1;
    }
    if (v == phi) {
        out->valid = 1;
        out->coeff = 1;
        return 1;
    }
    /*
     * Values unrelated to the induction variable are opaque integer
     * offsets.  Keep them in the expression only as an unknown displacement;
     * a pointer is still accepted later only when an explicit GADDR/ADDR
     * root was found.  This is needed for nested loops, where the address
     * contains an outer-loop offset in addition to the inner induction
     * variable.
     */
    if (udef[v] < 0) {
        out->valid = 1;
        return 1;
    }
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->op == IR_GADDR || d->op == IR_ADDR) {
        out->valid = 1;
        out->base_v = v;
        return 1;
    }
    if (d->op == IR_COPY || d->op == IR_SEXT || d->op == IR_ZEXT
        || d->op == IR_BITCAST)
        return vec_ptr_affine(fn, udef, is_const, cval, d->a, phi,
                              depth + 1, out);
    if (d->op == IR_ADD || d->op == IR_SUB) {
        VecPtrAffine a, b;
        if (!vec_ptr_affine(fn, udef, is_const, cval, d->a, phi,
                            depth + 1, &a)
            || !vec_ptr_affine(fn, udef, is_const, cval, d->b, phi,
                               depth + 1, &b)
            || !a.valid || !b.valid)
            return 0;
        if (a.base_v >= 0 && b.base_v >= 0) return 0;
        out->valid = 1;
        out->base_v = a.base_v >= 0 ? a.base_v : b.base_v;
        int64_t bcoeff = b.coeff;
        int64_t bdisp = b.disp;
        if (d->op == IR_SUB) {
            if (bcoeff == INT64_MIN || bdisp == INT64_MIN) return 0;
            bcoeff = -bcoeff;
            bdisp = -bdisp;
        }
        if (__builtin_add_overflow(a.coeff, bcoeff, &out->coeff)
            || __builtin_add_overflow(a.disp, bdisp, &out->disp))
            return 0;
        return 1;
    }
    if (d->op == IR_MUL || d->op == IR_SHL) {
        IRValue x = d->a, y = d->b;
        int64_t scale = 0;
        if (y >= 0 && y < fn->next_value_id && is_const[y])
            scale = d->op == IR_SHL ? (cval[y] >= 0 && cval[y] < 63
                                        ? (int64_t)1 << cval[y] : 0)
                                     : cval[y];
        else if (d->op == IR_MUL && x >= 0 && x < fn->next_value_id
                 && is_const[x]) {
            IRValue t = x; x = y; y = t;
            scale = cval[y];
        }
        if (scale == 0) return 0;
        VecPtrAffine a;
        if (!vec_ptr_affine(fn, udef, is_const, cval, x, phi,
                            depth + 1, &a)
            || !a.valid || a.base_v >= 0)
            return 0;
        out->valid = 1;
        if (__builtin_mul_overflow(a.coeff, scale, &out->coeff)
            || __builtin_mul_overflow(a.disp, scale, &out->disp))
            return 0;
        return 1;
    }
    /* Unknown scalar expression: it may be an invariant offset. */
    out->valid = 1;
    return 1;
}

static int vec_ptr_same_base(const IRFunction *fn, const int *udef,
                             int a, int b) {
    if (a < 0 || b < 0 || a >= fn->next_value_id || b >= fn->next_value_id)
        return 0;
    if (a == b) return 1;
    if (udef[a] < 0 || udef[b] < 0) return 0;
    const IRInst *ia = &fn->insts.data[udef[a]];
    const IRInst *ib = &fn->insts.data[udef[b]];
    if (ia->op != ib->op) return 0;
    if (ia->op == IR_GADDR)
        return ia->call_name && ib->call_name
            && strcmp(ia->call_name, ib->call_name) == 0;
    if (ia->op == IR_ADDR)
        return ia->a == ib->a;
    return 0;
}

/* ------------------------------------------------------------------ */
/* opt_loop_vectorize_narrow — x86 SSE2 kernel for mixed narrow loads */
/*                                                                    */
/* The integer promotions in a loop such as                             */
/*                                                                    */
/*   t = (signed char)a[i] + (short)b[i];                             */
/*   u = (unsigned char)c[i] + (unsigned short)d[i];                  */
/*   c[i] = (unsigned char)(u + t + invariant);                       */
/*   b[i] = (short)(t ^ d[i]);                                        */
/*                                                                    */
/* are awkward for the ordinary vector IR because the sources have     */
/* different element widths.  Keep the matcher deliberately structural */
/* and lower the whole four-array kernel to one target-specific IR op. */
/* It is only emitted for x86-64, where codegen has an SSE2 fallback.  */
/* ------------------------------------------------------------------ */

typedef struct NarrowVecMatch {
    int byte_store_idx;
    int short_store_idx;
    IRValue byte_dst, short_dst;
    IRValue sbyte_ptr, sshort_ptr, byte_ptr, word_ptr;
    IRValue round;
    IRValue phi_i;
    int inc_idx;
    int phi_copy_idx;
    size_t block_start, block_end;
} NarrowVecMatch;

static IRValue narrow_strip_cast(const IRFunction *fn, const int *udef,
                                 IRValue v) {
    for (int depth = 0; depth < 12 && v >= 0 && v < fn->next_value_id; depth++) {
        if (udef[v] < 0) break;
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op != IR_COPY && d->op != IR_SEXT && d->op != IR_ZEXT
            && d->op != IR_TRUNC && d->op != IR_BITCAST)
            break;
        v = d->a;
    }
    return v;
}

static int narrow_match_load(const IRFunction *fn, const int *udef,
                             IRValue v, int width, int is_unsigned,
                             IRValue *ptr, IRValue *load_v) {
    for (int depth = 0; depth < 12 && v >= 0 && v < fn->next_value_id; depth++) {
        if (udef[v] < 0) return 0;
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op == IR_LOAD_PTR) {
            if (d->width != width || d->is_volatile || d->is_float
                || d->is_unsigned != is_unsigned)
                return 0;
            if (ptr) *ptr = d->a;
            if (load_v) *load_v = v;
            return 1;
        }
        if (d->op != IR_COPY && d->op != IR_SEXT && d->op != IR_ZEXT
            && d->op != IR_TRUNC && d->op != IR_BITCAST)
            return 0;
        v = d->a;
    }
    return 0;
}

static int narrow_match_signed_sum(const IRFunction *fn, const int *udef,
                                   IRValue v, IRValue *sbyte_ptr,
                                   IRValue *sshort_ptr) {
    v = narrow_strip_cast(fn, udef, v);
    if (v < 0 || v >= fn->next_value_id || udef[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->op != IR_ADD || d->is_float || d->width != 4) return 0;
    IRValue p0 = -1, p1 = -1;
    if (!narrow_match_load(fn, udef, d->a, 1, 0, &p0, NULL)
        || !narrow_match_load(fn, udef, d->b, 2, 0, &p1, NULL)) {
        p0 = p1 = -1;
        if (!narrow_match_load(fn, udef, d->a, 2, 0, &p1, NULL)
            || !narrow_match_load(fn, udef, d->b, 1, 0, &p0, NULL))
            return 0;
    }
    *sbyte_ptr = p0;
    *sshort_ptr = p1;
    return 1;
}

static int narrow_match_xor(const IRFunction *fn, const int *udef, IRValue v,
                            IRValue *sbyte_ptr, IRValue *sshort_ptr,
                            IRValue *word_ptr) {
    v = narrow_strip_cast(fn, udef, v);
    if (v < 0 || v >= fn->next_value_id || udef[v] < 0) return 0;
    const IRInst *x = &fn->insts.data[udef[v]];
    if (x->op != IR_BXOR || x->is_float || x->width != 4) return 0;
    for (int side = 0; side < 2; side++) {
        IRValue t = side ? x->b : x->a;
        IRValue w = side ? x->a : x->b;
        IRValue sb = -1, ss = -1, wp = -1;
        if (!narrow_match_signed_sum(fn, udef, t, &sb, &ss)
            || !narrow_match_load(fn, udef, w, 2, 1, &wp, NULL))
            continue;
        *sbyte_ptr = sb;
        *sshort_ptr = ss;
        *word_ptr = wp;
        return 1;
    }
    return 0;
}

static int narrow_collect_add_terms(const IRFunction *fn, const int *udef,
                                    IRValue v, IRValue *terms, int *nterms) {
    v = narrow_strip_cast(fn, udef, v);
    if (v < 0 || v >= fn->next_value_id) return 0;
    if (udef[v] >= 0) {
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op == IR_ADD && !d->is_float && d->width == 4)
            return narrow_collect_add_terms(fn, udef, d->a, terms, nterms)
                && narrow_collect_add_terms(fn, udef, d->b, terms, nterms);
    }
    if (*nterms >= 8) return 0;
    terms[(*nterms)++] = v;
    return 1;
}

static void narrow_mark_keep_value(const IRFunction *fn, const int *udef,
                                   size_t start, size_t end, IRValue v,
                                   char *keep) {
    if (v < 0 || v >= fn->next_value_id || udef[v] < (int)start
        || udef[v] >= (int)end)
        return;
    int di = udef[v];
    if (keep[di]) return;
    keep[di] = 1;
    const IRInst *d = &fn->insts.data[di];
    narrow_mark_keep_value(fn, udef, start, end, d->a, keep);
    narrow_mark_keep_value(fn, udef, start, end, d->b, keep);
    narrow_mark_keep_value(fn, udef, start, end, d->c, keep);
    narrow_mark_keep_value(fn, udef, start, end, d->d, keep);
}

static int narrow_inst_uses(const IRInst *in, IRValue v) {
    if (in->a == v || in->b == v || in->c == v || in->d == v
        || in->call_callee == v)
        return 1;
    for (int i = 0; i < in->call_nargs; i++)
        if (in->call_args[i] == v) return 1;
    return 0;
}

static int narrow_same_ptr(const IRFunction *fn, const int *udef,
                           const char *is_const, const int64_t *cval,
                           IRValue a, IRValue b, IRValue phi, int64_t coeff) {
    VecPtrAffine aa, bb;
    if (!vec_ptr_affine(fn, udef, is_const, cval, a, phi, 0, &aa)
        || !vec_ptr_affine(fn, udef, is_const, cval, b, phi, 0, &bb))
        return 0;
    return aa.valid && bb.valid && aa.base_v >= 0 && bb.base_v >= 0
        && aa.coeff == coeff && bb.coeff == coeff
        && aa.disp == bb.disp
        && vec_ptr_same_base(fn, udef, aa.base_v, bb.base_v);
}

static int opt_loop_vectorize_narrow(IRFunction *fn) {
    const TargetDesc *tgt = target_current();
    if (!tgt || tgt->arch != TARGET_ARCH_X86_64 || !fn
        || fn->next_value_id <= 0 || fn->insts.len == 0
        || fn_has_nonlocal_cf(fn))
        return 0;

    int nv = fn->next_value_id;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    if (cfg.num < 2) {
        cfg_free(&cfg);
        return 0;
    }
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    for (size_t bi = 0; bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end <= blk->start + 6
            || fn->insts.data[blk->start].op != IR_LABEL)
            continue;
        const IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR
            || cbr->imm != fn->insts.data[blk->start].imm)
            continue;

        int pre = -1, noutside = 0;
        for (size_t pi = 0; pi < blk->num_preds; pi++) {
            int p = blk->preds[pi];
            if (p >= 0 && p != (int)bi) {
                pre = p;
                noutside++;
            }
        }
        if (noutside != 1 || pre < 0 || cbr->a < 0
            || cbr->a >= nv || udef[cbr->a] < 0)
            continue;
        const IRInst *cmp = &fn->insts.data[udef[cbr->a]];
        if (cmp->op != IR_LT || cmp->is_float || cmp->width != 4)
            continue;
        IRValue phi_i = cmp->a, limit = cmp->b;
        if (phi_i < 0 || phi_i >= nv || limit < 0 || limit >= nv
            || !is_const[limit] || cval[limit] < 8
            || (cval[limit] & 7) != 0 || opt_val_width(fn, phi_i) != 4)
            continue;

        int init_ok = 0;
        for (size_t ii = 0; ii < blk->start; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->dst == phi_i
                && ((in->op == IR_CONST && in->imm == 0)
                    || (in->op == IR_COPY && in->a >= 0
                        && in->a < nv && is_const[in->a]
                        && cval[in->a] == 0))) {
                init_ok = 1;
                break;
            }
        }
        if (!init_ok) continue;

        int phi_defs = 0, inc_idx = -1, phi_copy_idx = -1;
        IRValue i_next = -1;
        char *def_in_blk = xmalloc((size_t)nv);
        memset(def_in_blk, 0, (size_t)nv);
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->dst >= 0 && in->dst < nv) {
                def_in_blk[in->dst] = 1;
                if (in->dst == phi_i) {
                    phi_defs++;
                    if (in->op != IR_COPY) phi_defs = 99;
                    else {
                        i_next = in->a;
                        phi_copy_idx = (int)ii;
                    }
                }
            }
        }
        if (phi_defs != 1 || i_next < 0 || i_next >= nv
            || udef[i_next] < 0) {
            free(def_in_blk);
            continue;
        }
        const IRInst *inc = &fn->insts.data[udef[i_next]];
        if (inc->op != IR_ADD || inc->is_float || inc->width != 4
            || !((inc->a == phi_i && inc->b >= 0 && inc->b < nv
                  && is_const[inc->b] && cval[inc->b] == 1)
                 || (inc->b == phi_i && inc->a >= 0 && inc->a < nv
                  && is_const[inc->a] && cval[inc->a] == 1))) {
            free(def_in_blk);
            continue;
        }
        inc_idx = udef[i_next];

        int byte_store_idx = -1, short_store_idx = -1;
        IRValue byte_dst = -1, short_dst = -1;
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->op == IR_LOAD_PTR) {
                if (in->is_volatile || in->is_float
                    || (in->width != 1 && in->width != 2)) {
                    byte_store_idx = -2;
                    break;
                }
            } else if (in->op == IR_STORE_PTR) {
                if (in->is_volatile || (in->width != 1 && in->width != 2)
                    || (in->width == 1 && byte_store_idx >= 0)
                    || (in->width == 2 && short_store_idx >= 0)) {
                    byte_store_idx = -2;
                    break;
                }
                if (in->width == 1) {
                    byte_store_idx = (int)ii;
                    byte_dst = in->a;
                } else {
                    short_store_idx = (int)ii;
                    short_dst = in->a;
                }
            }
        }
        if (byte_store_idx < 0 || short_store_idx < 0) {
            free(def_in_blk);
            continue;
        }

        const IRInst *bs = &fn->insts.data[byte_store_idx];
        const IRInst *ss = &fn->insts.data[short_store_idx];
        IRValue sbyte_ptr = -1, sshort_ptr = -1, word_ptr = -1;
        if (!narrow_match_xor(fn, udef, ss->b, &sbyte_ptr, &sshort_ptr,
                              &word_ptr)) {
            free(def_in_blk);
            continue;
        }
        IRValue sum = bs->b;
        IRValue byte_ptr = -1, sum_word_ptr = -1;
        IRValue terms[8];
        int nterms = 0;
        if (!narrow_collect_add_terms(fn, udef, sum, terms, &nterms)
            || nterms != 5) {
            free(def_in_blk);
            continue;
        }
        IRValue round = -1;
        int got_sb = 0, got_ss = 0, got_b = 0, got_w = 0;
        for (int ti = 0; ti < nterms; ti++) {
            IRValue p = -1;
            if (narrow_match_load(fn, udef, terms[ti], 1, 0, &p, NULL)) {
                if (p != sbyte_ptr || got_sb) { got_sb = -1; break; }
                got_sb = 1;
            } else if (narrow_match_load(fn, udef, terms[ti], 2, 0,
                                         &p, NULL)) {
                if (p != sshort_ptr || got_ss) { got_ss = -1; break; }
                got_ss = 1;
            } else if (narrow_match_load(fn, udef, terms[ti], 1, 1,
                                         &p, NULL)) {
                if (got_b) { got_b = -1; break; }
                byte_ptr = p;
                got_b = 1;
            } else if (narrow_match_load(fn, udef, terms[ti], 2, 1,
                                         &p, NULL)) {
                if (p != word_ptr || got_w) { got_w = -1; break; }
                sum_word_ptr = p;
                got_w = 1;
            } else {
                IRValue base = narrow_strip_cast(fn, udef, terms[ti]);
                if (base < 0 || base >= nv || opt_val_float(fn, base)
                    || opt_val_width(fn, base) > 4
                    || def_in_blk[base] || round >= 0) {
                    round = -2;
                    break;
                }
                round = terms[ti];
            }
        }
        if (got_sb != 1 || got_ss != 1 || got_b != 1 || got_w != 1
            || round < 0 || sum_word_ptr != word_ptr) {
            free(def_in_blk);
            continue;
        }
        /* The two output stores must update the same arrays as their input
         * loads.  The remaining two roots must be disjoint from them. */
        VecPtrAffine ba, sa, sba, ssa, bsrc, wsrc;
        if (!vec_ptr_affine(fn, udef, is_const, cval, byte_dst, phi_i, 0, &ba)
            || !vec_ptr_affine(fn, udef, is_const, cval, byte_ptr, phi_i, 0, &bsrc)
            || !vec_ptr_affine(fn, udef, is_const, cval, short_dst, phi_i, 0, &sa)
            || !vec_ptr_affine(fn, udef, is_const, cval, sbyte_ptr, phi_i, 0, &sba)
            || !vec_ptr_affine(fn, udef, is_const, cval, sshort_ptr, phi_i, 0, &ssa)
            || !vec_ptr_affine(fn, udef, is_const, cval, word_ptr, phi_i, 0, &wsrc))
        {
            free(def_in_blk);
            continue;
        }
        if (!vec_ptr_affine(fn, udef, is_const, cval, word_ptr, phi_i, 0, &wsrc)
            || !ba.valid || !sa.valid || !sba.valid || !ssa.valid
            || !bsrc.valid || !wsrc.valid || ba.base_v < 0 || bsrc.base_v < 0
            || sa.base_v < 0 || sba.base_v < 0 || ssa.base_v < 0
            || wsrc.base_v < 0
            || ba.coeff != 1 || sba.coeff != 1 || bsrc.coeff != 1
            || sa.coeff != 2 || ssa.coeff != 2 || wsrc.coeff != 2
            || !narrow_same_ptr(fn, udef, is_const, cval,
                                byte_dst, byte_ptr, phi_i, 1)
            || !narrow_same_ptr(fn, udef, is_const, cval,
                                short_dst, sshort_ptr, phi_i, 2))
        {
            free(def_in_blk);
            continue;
        }
        int roots[4] = { ba.base_v, sba.base_v, sa.base_v, wsrc.base_v };
        int distinct = 1;
        for (int x = 0; x < 4; x++)
            for (int y = x + 1; y < 4; y++)
                if (vec_ptr_same_base(fn, udef, roots[x], roots[y]))
                    distinct = 0;
        if (!distinct) {
            free(def_in_blk);
            continue;
        }

        char *keep = xmalloc(fn->insts.len);
        memset(keep, 0, fn->insts.len);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              cbr->a, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              byte_dst, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              short_dst, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              sbyte_ptr, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              sshort_ptr, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              byte_ptr, keep);
        narrow_mark_keep_value(fn, udef, blk->start, blk->end - 1,
                              word_ptr, keep);
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
            if ((int)ii == inc_idx || (int)ii == phi_copy_idx)
                keep[ii] = 1;
            if (fn->insts.data[ii].op == IR_DBG_VALUE)
                keep[ii] = 1;
        }
        char *remove = xmalloc(fn->insts.len);
        memset(remove, 0, fn->insts.len);
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++)
            if (!keep[ii]) remove[ii] = 1;
        int bad = 0;
        for (size_t ii = 0; ii < fn->insts.len && !bad; ii++) {
            if (!remove[ii] || fn->insts.data[ii].dst < 0) continue;
            IRValue dv = fn->insts.data[ii].dst;
            for (size_t jj = 0; jj < fn->insts.len; jj++) {
                if (remove[jj] || fn->insts.data[jj].op == IR_DBG_VALUE)
                    continue;
                if ((int)jj == inc_idx) continue; /* rewritten below */
                if (narrow_inst_uses(&fn->insts.data[jj], dv)) {
                    bad = 1;
                    break;
                }
            }
        }
        if (bad) {
            free(remove); free(keep); free(def_in_blk);
            continue;
        }

        /* 16-wide when the trip count allows it: two 8-wide kernels per
         * iteration, so the address setup is paid half as often. */
        int lanes = (cval[limit] >= 16 && (cval[limit] & 15) == 0) ? 16 : 8;
        IRValue temp_slot = fn->next_value_id++;
        IRValue temp_ptr = fn->next_value_id++;
        IRValue step8 = fn->next_value_id++;
        opt_set_value_meta(fn, temp_slot, 32, 1, 0);
        opt_set_value_meta(fn, temp_ptr, 8, 1, 0);
        opt_set_value_meta(fn, step8, 4, 1, 0);
        SourceLoc loc = fn->insts.data[byte_store_idx].loc;
        IRInstArray out;
        out.data = xmalloc((fn->insts.len + 8) * sizeof(IRInst));
        out.len = 0;
        out.cap = fn->insts.len + 8;
        int nparams = inline_count_params(fn);
        for (size_t ii = 0; ii < fn->insts.len; ii++) {
            if (ii == (size_t)nparams) {
                IRInst al = opt_make_inst(IR_ALLOCA, temp_slot, -1, -1,
                                          0, 32, 1, 0, loc);
                al.alloca_bytes = 32;
                al.align16 = 1;
                opt_push_inst(&out, al);
                opt_push_inst(&out, opt_make_inst(IR_ADDR, temp_ptr,
                                                   temp_slot, -1, 0, 8, 1, 0,
                                                   loc));
            }
            if (ii == (size_t)inc_idx) {
                IRInst vi = opt_make_inst(IR_VNARROW, byte_dst, sbyte_ptr,
                                          sshort_ptr, lanes, 16, 1, 0, loc);
                vi.c = byte_ptr;
                vi.d = word_ptr;
                vi.call_nargs = 3;
                vi.call_args = xmalloc(3 * sizeof(IRValue));
                vi.call_args[0] = short_dst;
                vi.call_args[1] = round;
                vi.call_args[2] = temp_ptr;
                opt_push_inst(&out, vi);
                opt_push_inst(&out, opt_make_inst(IR_CONST, step8, -1, -1,
                                                   lanes, 4, 1, 0, loc));
            }
            if (remove[ii]) continue;
            IRInst in = fn->insts.data[ii];
            if ((int)ii == inc_idx) {
                in.a = (inc->a == phi_i) ? phi_i : step8;
                in.b = (inc->a == phi_i) ? step8 : phi_i;
            }
            opt_push_inst(&out, in);
        }
        free(fn->insts.data);
        fn->insts = out;
        free(remove);
        free(keep);
        free(def_in_blk);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        cfg_free(&cfg);
        return 1;
    }
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    cfg_free(&cfg);
    return 0;
}

static int opt_loop_vectorize4(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    size_t nb = cfg.num;
    if (nb < 2) {
        cfg_free(&cfg);
        return 0;
    }

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int nparams = inline_count_params(fn);
    for (size_t bi = 0; bi < nb; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end <= blk->start + 4) continue;
        if (fn->insts.data[blk->start].op != IR_LABEL) continue;
        const IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || (int)cbr->imm != (int)fn->insts.data[blk->start].imm)
            continue;
        int exit_lbl = cbr->b;
        if (exit_lbl == (int)fn->insts.data[blk->start].imm) continue;

        int pre = -1;
        int noutside = 0;
        for (size_t pi = 0; pi < blk->num_preds; pi++) {
            int p = blk->preds[pi];
            if (p >= 0 && (size_t)p < nb && p != (int)bi) {
                pre = p;
                noutside++;
            }
        }
        if (noutside != 1 || pre < 0)
            continue;

        IRValue cond_v = cbr->a;
        if (cond_v < 0 || cond_v >= nv || udef[cond_v] < 0) continue;
        const IRInst *cmp = &fn->insts.data[udef[cond_v]];
        if (cmp->op != IR_LT || cmp->is_float || cmp->width != 4) continue;
        IRValue phi_i = cmp->a;
        IRValue limit = cmp->b;
        if (phi_i < 0 || phi_i >= nv || limit < 0 || limit >= nv
            || !is_const[limit] || cval[limit] < 4
            || (cval[limit] & 3) != 0 || opt_val_width(fn, phi_i) != 4
            || opt_val_float(fn, phi_i))
            continue;

        int init_ok = 0;
        for (size_t ii = 0; ii < blk->start; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->dst != phi_i) continue;
            if (in->op == IR_CONST && in->imm == 0)
                init_ok = 1;
            else if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                     && is_const[in->a] && cval[in->a] == 0)
                init_ok = 1;
        }
        if (!init_ok) continue;

        int phi_defs = 0;
        int inc_idx = -1;
        IRValue i_next = -1;
        char *def_in_blk = xmalloc((size_t)nv);
        memset(def_in_blk, 0, (size_t)nv);
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->dst >= 0 && in->dst < nv) {
                def_in_blk[in->dst] = 1;
                if (in->dst == phi_i) {
                    phi_defs++;
                    if (in->op != IR_COPY) {
                        phi_defs = 99;
                        break;
                    }
                    i_next = in->a;
                }
            }
        }
        if (phi_defs != 1 || i_next < 0 || i_next >= nv || udef[i_next] < 0) {
            free(def_in_blk);
            continue;
        }
        const IRInst *inc = &fn->insts.data[udef[i_next]];
        if (inc->op != IR_ADD || inc->is_float || inc->width != 4
            || !((inc->a == phi_i && inc->b >= 0 && inc->b < nv
                  && is_const[inc->b] && cval[inc->b] == 1)
                 || (inc->b == phi_i && inc->a >= 0 && inc->a < nv
                     && is_const[inc->a] && cval[inc->a] == 1))) {
            free(def_in_blk);
            continue;
        }
        inc_idx = udef[i_next];

        int store_idx = -1;
        IRValue cptr = -1, stored = -1;
        int extra_mem = 0;
        for (size_t ii = blk->start + 1; ii < blk->end - 1; ii++) {
            const IRInst *in = &fn->insts.data[ii];
            if (in->op == IR_LOAD_PTR || in->op == IR_STORE_PTR) {
                if (in->is_volatile || in->width != 4) {
                    extra_mem = 1;
                    break;
                }
                if (in->op == IR_STORE_PTR) {
                    if (store_idx >= 0) {
                        extra_mem = 1;
                        break;
                    }
                    store_idx = (int)ii;
                    cptr = in->a;
                    stored = in->b;
                }
            }
        }
        if (extra_mem || store_idx < 0 || cptr < 0 || stored < 0
            || udef[stored] < 0) {
            free(def_in_blk);
            continue;
        }

        const IRInst *sum = &fn->insts.data[udef[stored]];
        if (sum->op != IR_ADD || sum->is_float || sum->width != 4) {
            free(def_in_blk);
            continue;
        }
        IRValue cload = -1, mul = -1, bload = -1, bptr = -1, invariant = -1;
        for (int side = 0; side < 2; side++) {
            IRValue v = side ? sum->b : sum->a;
            if (v < 0 || v >= nv || udef[v] < 0) continue;
            const IRInst *d = &fn->insts.data[udef[v]];
            if (d->op == IR_LOAD_PTR && d->a == cptr && d->width == 4)
                cload = v;
            if (d->op == IR_MUL && d->width == 4 && !d->is_float)
                mul = v;
        }
        if (cload < 0 || mul < 0 || udef[mul] < 0) {
            free(def_in_blk);
            continue;
        }
        const IRInst *mul_in = &fn->insts.data[udef[mul]];
        for (int side = 0; side < 2; side++) {
            IRValue v = side ? mul_in->b : mul_in->a;
            if (v < 0 || v >= nv || udef[v] < 0) {
                if (v >= 0 && v < nv && !def_in_blk[v]) invariant = v;
                continue;
            }
            const IRInst *d = &fn->insts.data[udef[v]];
            if (d->op == IR_LOAD_PTR && d->width == 4
                && udef[v] >= (int)blk->start && udef[v] < (int)blk->end) {
                bload = v;
                bptr = d->a;
            } else if (!def_in_blk[v]) {
                invariant = v;
            }
        }
        if (bload < 0 || bptr < 0 || invariant < 0
            || invariant == cptr || opt_val_width(fn, invariant) != 4
            || opt_val_float(fn, invariant))
            {
            free(def_in_blk);
            continue;
        }
        VecPtrAffine c_aff, b_aff;
        if (!vec_ptr_affine(fn, udef, is_const, cval, cptr, phi_i, 0,
                            &c_aff)
            || !vec_ptr_affine(fn, udef, is_const, cval, bptr, phi_i, 0,
                               &b_aff)
            || !c_aff.valid || !b_aff.valid
            || c_aff.base_v < 0 || b_aff.base_v < 0
            || c_aff.coeff != 4 || b_aff.coeff != 4
            || vec_ptr_same_base(fn, udef, c_aff.base_v, b_aff.base_v)) {
            free(def_in_blk);
            continue;
        }

        int mul_idx = udef[mul];
        int sum_idx = udef[stored];
        int cload_idx = udef[cload];
        int bload_idx = udef[bload];
        int target[5] = { cload_idx, bload_idx, mul_idx, sum_idx, store_idx };
        int bad_use = 0;
        for (size_t ii = 0; ii < fn->insts.len && !bad_use; ii++) {
            int is_target = 0;
            for (int k = 0; k < 5; k++)
                if ((int)ii == target[k]) is_target = 1;
            if (is_target) continue;
            const IRInst *in = &fn->insts.data[ii];
            if (in->a == cload || in->a == bload || in->a == mul
                || in->a == stored || in->b == cload || in->b == bload
                || in->b == mul || in->b == stored
                || in->c == cload || in->c == bload || in->c == mul
                || in->c == stored || in->d == cload || in->d == bload
                || in->d == mul || in->d == stored)
                bad_use = 1;
        }
        if (bad_use) {
            free(def_in_blk);
            continue;
        }

        /* Allocate two 16-byte stack buffers: one broadcast and one product. */
        IRValue broadcast_slot = fn->next_value_id++;
        IRValue product_slot = fn->next_value_id++;
        IRValue broadcast_ptr = fn->next_value_id++;
        IRValue product_ptr = fn->next_value_id++;
        IRValue off4 = fn->next_value_id++;
        IRValue off8 = fn->next_value_id++;
        IRValue off12 = fn->next_value_id++;
        IRValue lane1 = fn->next_value_id++;
        IRValue lane2 = fn->next_value_id++;
        IRValue lane3 = fn->next_value_id++;
        IRValue step4 = fn->next_value_id++;
        opt_set_value_meta(fn, broadcast_slot, 16, 1, 0);
        opt_set_value_meta(fn, product_slot, 16, 1, 0);
        opt_set_value_meta(fn, broadcast_ptr, 8, 1, 0);
        opt_set_value_meta(fn, product_ptr, 8, 1, 0);
        opt_set_value_meta(fn, off4, 8, 1, 0);
        opt_set_value_meta(fn, off8, 8, 1, 0);
        opt_set_value_meta(fn, off12, 8, 1, 0);
        opt_set_value_meta(fn, lane1, 8, 1, 0);
        opt_set_value_meta(fn, lane2, 8, 1, 0);
        opt_set_value_meta(fn, lane3, 8, 1, 0);
        opt_set_value_meta(fn, step4, 4, 1, 0);

        size_t pre_ins = cfg.blocks[pre].end;
        if (pre_ins > cfg.blocks[pre].start) {
            IROpcode op = fn->insts.data[pre_ins - 1].op;
            if (op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
                || op == IR_JMP_PTR || op == IR_RETURN)
                pre_ins--;
        }
        SourceLoc loc = fn->loc;
        IRInstArray out;
        out.data = xmalloc((fn->insts.len + 32) * sizeof(IRInst));
        out.len = 0;
        out.cap = fn->insts.len + 32;
        for (size_t ii = 0; ii < fn->insts.len; ii++) {
            if (ii == (size_t)nparams) {
                IRInst al = opt_make_inst(IR_ALLOCA, broadcast_slot, -1, -1,
                                          0, 16, 1, 0, loc);
                al.alloca_bytes = 16;
                al.align16 = 1;
                opt_push_inst(&out, al);
                al.dst = product_slot;
                opt_push_inst(&out, al);
                opt_push_inst(&out, opt_make_inst(IR_ADDR, broadcast_ptr,
                                                   broadcast_slot, -1, 0,
                                                   8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_ADDR, product_ptr,
                                                   product_slot, -1, 0,
                                                   8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, off4, -1, -1,
                                                   4, 8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, off8, -1, -1,
                                                   8, 8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, off12, -1, -1,
                                                   12, 8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_ADD, lane1,
                                                   broadcast_ptr, off4, 0,
                                                   8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_ADD, lane2,
                                                   broadcast_ptr, off8, 0,
                                                   8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_ADD, lane3,
                                                   broadcast_ptr, off12, 0,
                                                   8, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_CONST, step4, -1, -1,
                                                   4, 4, 1, 0, loc));
            }
            if (ii == pre_ins) {
                opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1,
                                                   broadcast_ptr, invariant,
                                                   0, 4, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1,
                                                   lane1, invariant, 0,
                                                   4, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1,
                                                   lane2, invariant, 0,
                                                   4, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1,
                                                   lane3, invariant, 0,
                                                   4, 1, 0, loc));
            }
            if (ii == (size_t)store_idx) {
                opt_push_inst(&out, opt_make_inst(IR_VMUL, product_ptr,
                                                   broadcast_ptr, bptr,
                                                   4, 16, 1, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_VADD, cptr,
                                                   cptr, product_ptr,
                                                   4, 16, 1, 0, loc));
            }
            int skip = 0;
            for (int k = 0; k < 5; k++)
                if ((int)ii == target[k]) skip = 1;
            if (skip) continue;
            IRInst in = fn->insts.data[ii];
            if ((int)ii == inc_idx) {
                in.a = (inc->a == phi_i) ? phi_i : step4;
                in.b = (inc->a == phi_i) ? step4 : phi_i;
            }
            opt_push_inst(&out, in);
        }
        free(fn->insts.data);
        fn->insts = out;
        free(def_in_blk);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        cfg_free(&cfg);
        return 1;
    }

    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    cfg_free(&cfg);
    return 0;
}


/* opt_slp_i32x4 — pack four adjacent 32-bit integer adds of the form
 *
 *   *(dst + k) = *(src0 + k) + *(src1 + k);   k in {0,4,8,12}
 *
 * into one 16-byte IR_VADD.  This is a generic superword (SLP) rewrite,
 * not a counted-loop vectorizer: it fires on unrolled or straight-line
 * field groups such as a 4-int struct add. */
typedef struct {
    IRValue leaf[8];
    const char *gname[8];
    int64_t coeff[8];
    int n;
    int64_t disp;
} SlpAff;

static int slp_aff_add_term(SlpAff *a, IRValue leaf, const char *gname,
                            int64_t c) {
    if (!a || c == 0) return 1;
    for (int i = 0; i < a->n; i++) {
        int same = gname ? (a->gname[i] && strcmp(a->gname[i], gname) == 0)
                         : (!a->gname[i] && a->leaf[i] == leaf);
        if (same) {
            if (__builtin_add_overflow(a->coeff[i], c, &a->coeff[i])) return 0;
            return 1;
        }
    }
    if (a->n >= 8) return 0;
    a->leaf[a->n] = leaf;
    a->gname[a->n] = gname;
    a->coeff[a->n] = c;
    a->n++;
    return 1;
}

static int slp_aff_same_terms(const SlpAff *a, const SlpAff *b) {
    if (!a || !b || a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++) {
        int found = 0;
        for (int j = 0; j < b->n; j++) {
            int same = a->gname[i]
                ? (b->gname[j] && strcmp(a->gname[i], b->gname[j]) == 0)
                : (!b->gname[j] && a->leaf[i] == b->leaf[j]);
            if (same) {
                if (a->coeff[i] != b->coeff[j]) return 0;
                found = 1;
                break;
            }
        }
        if (!found) return 0;
    }
    return 1;
}

static int slp_affine(const IRFunction *fn, const int *udef,
                      const char *is_const, const int64_t *cval,
                      IRValue v, SlpAff *out, int depth) {
    if (!fn || !out || depth > 24 || v < 0 || v >= fn->next_value_id)
        return 0;
    memset(out, 0, sizeof(*out));
    if (is_const[v]) {
        out->disp = cval[v];
        return 1;
    }
    if (udef[v] < 0) {
        return slp_aff_add_term(out, v, NULL, 1);
    }
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
        || d->op == IR_BITCAST || d->op == IR_TRUNC)
        return slp_affine(fn, udef, is_const, cval, d->a, out, depth + 1);
    if (d->op == IR_GADDR)
        return slp_aff_add_term(out, -1, d->call_name, 1);
    if (d->op == IR_ADDR)
        return slp_aff_add_term(out, d->a, NULL, 1);
    if ((d->op == IR_ADD || d->op == IR_SUB) && !d->is_float) {
        SlpAff A, B;
        if (!slp_affine(fn, udef, is_const, cval, d->a, &A, depth + 1)
            || !slp_affine(fn, udef, is_const, cval, d->b, &B, depth + 1))
            return 0;
        int neg = (d->op == IR_SUB);
        *out = A;
        if (neg) {
            if (B.disp == INT64_MIN) return 0;
            if (__builtin_add_overflow(A.disp, -B.disp, &out->disp)) return 0;
            for (int i = 0; i < B.n; i++) {
                int64_t c = B.coeff[i];
                if (c == INT64_MIN) return 0;
                if (!slp_aff_add_term(out, B.leaf[i], B.gname[i], -c))
                    return 0;
            }
        } else {
            if (__builtin_add_overflow(A.disp, B.disp, &out->disp)) return 0;
            for (int i = 0; i < B.n; i++)
                if (!slp_aff_add_term(out, B.leaf[i], B.gname[i], B.coeff[i]))
                    return 0;
        }
        return 1;
    }
    if ((d->op == IR_MUL || d->op == IR_SHL) && !d->is_float) {
        IRValue x = d->a, y = d->b;
        int64_t scale = 0;
        if (y >= 0 && y < fn->next_value_id && is_const[y])
            scale = d->op == IR_SHL
                ? (cval[y] >= 0 && cval[y] < 63 ? (int64_t)1 << cval[y] : 0)
                : cval[y];
        else if (d->op == IR_MUL && x >= 0 && x < fn->next_value_id
                 && is_const[x]) {
            IRValue tmp = x; x = y; y = tmp;
            scale = cval[y];
        }
        if (scale == 0) return slp_aff_add_term(out, v, NULL, 1);
        SlpAff A;
        if (!slp_affine(fn, udef, is_const, cval, x, &A, depth + 1))
            return 0;
        *out = A;
        if (__builtin_mul_overflow(A.disp, scale, &out->disp)) return 0;
        out->n = 0;
        for (int i = 0; i < A.n; i++) {
            int64_t c;
            if (__builtin_mul_overflow(A.coeff[i], scale, &c)) return 0;
            if (!slp_aff_add_term(out, A.leaf[i], A.gname[i], c)) return 0;
        }
        return 1;
    }
    return slp_aff_add_term(out, v, NULL, 1);
}

static IRValue slp_peel_copy(const IRFunction *fn, const int *udef, IRValue v) {
    int n = 0;
    while (v >= 0 && v < fn->next_value_id && udef[v] >= 0 && n++ < 8) {
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op != IR_COPY) break;
        v = d->a;
    }
    return v;
}

typedef struct {
    size_t store_i, add_i, ld0_i, ld1_i;
    IRValue dst_ptr, src0_ptr, src1_ptr;
    SlpAff dst_aff, src0_aff, src1_aff;
    SourceLoc loc;
} SlpLane;

static int opt_slp_i32x4(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t ui = 0; ui < fn->insts.len; ui++) {
        const IRInst *in = &fn->insts.data[ui];
        if (in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->b >= 0 && in->b < nv) use_cnt[in->b]++;
        if (in->c >= 0 && in->c < nv) use_cnt[in->c]++;
        if (in->d >= 0 && in->d < nv) use_cnt[in->d]++;
        if (in->call_callee >= 0 && in->call_callee < nv) use_cnt[in->call_callee]++;
        if (in->call_args) {
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv) use_cnt[av]++;
            }
        }
    }

    char *skip = xmalloc(fn->insts.len);
    memset(skip, 0, fn->insts.len);
    int changed = 0;

    for (size_t bi = 0; bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end < blk->start + 8) continue;

        SlpLane lanes[32];
        int nlanes = 0;
        for (size_t ii = blk->start; ii < blk->end && nlanes < 32; ii++) {
            const IRInst *st = &fn->insts.data[ii];
            if (st->op != IR_STORE_PTR || st->is_float || st->is_volatile
                || st->width != 4 || st->b < 0 || st->b >= nv
                || st->a < 0 || st->a >= nv)
                continue;
            /* Store must be the sole use of the add (and of any COPY
             * wrapping it).  Loads may have other uses — the rewrite
             * keeps a load when use_cnt > 1 (e.g. v.x also updated
             * after p += v). */
            if (use_cnt[st->b] != 1) continue;
            IRValue sumv = slp_peel_copy(fn, udef, st->b);
            if (udef[sumv] < 0 || def_cnt[sumv] != 1 || use_cnt[sumv] != 1)
                continue;
            const IRInst *add = &fn->insts.data[udef[sumv]];
            if (add->op != IR_ADD || add->is_float || add->width != 4
                || add->a < 0 || add->a >= nv || add->b < 0 || add->b >= nv)
                continue;
            IRValue a0 = slp_peel_copy(fn, udef, add->a);
            IRValue a1 = slp_peel_copy(fn, udef, add->b);
            if (udef[a0] < 0 || udef[a1] < 0)
                continue;
            const IRInst *l0 = &fn->insts.data[udef[a0]];
            const IRInst *l1 = &fn->insts.data[udef[a1]];
            if (l0->op != IR_LOAD_PTR || l1->op != IR_LOAD_PTR
                || l0->is_float || l1->is_float || l0->is_volatile
                || l1->is_volatile || l0->width != 4 || l1->width != 4
                || l0->a < 0 || l1->a < 0)
                continue;
            SlpLane ln;
            memset(&ln, 0, sizeof(ln));
            ln.store_i = ii;
            ln.add_i = (size_t)udef[sumv];
            ln.ld0_i = (size_t)udef[a0];
            ln.ld1_i = (size_t)udef[a1];
            ln.dst_ptr = st->a;
            ln.src0_ptr = l0->a;
            ln.src1_ptr = l1->a;
            ln.loc = st->loc;
            if (!slp_affine(fn, udef, is_const, cval, ln.dst_ptr,
                            &ln.dst_aff, 0)
                || !slp_affine(fn, udef, is_const, cval, ln.src0_ptr,
                               &ln.src0_aff, 0)
                || !slp_affine(fn, udef, is_const, cval, ln.src1_ptr,
                               &ln.src1_aff, 0))
                continue;
            lanes[nlanes++] = ln;
        }

        /* Try each unused lane as the 0-offset head of a 4-wide group. */
        char used[32];
        memset(used, 0, sizeof(used));
        for (int h = 0; h < nlanes; h++) {
            if (used[h]) continue;
            int idx[4] = {h, -1, -1, -1};
            int64_t d0 = lanes[h].dst_aff.disp;
            int found = 1;
            for (int k = 1; k < 4; k++) {
                int hit = -1;
                for (int i = 0; i < nlanes; i++) {
                    if (used[i] || i == h) continue;
                    if (!slp_aff_same_terms(&lanes[i].dst_aff, &lanes[h].dst_aff))
                        continue;
                    if (!slp_aff_same_terms(&lanes[i].src0_aff, &lanes[h].src0_aff))
                        continue;
                    if (!slp_aff_same_terms(&lanes[i].src1_aff, &lanes[h].src1_aff))
                        continue;
                    if (lanes[i].dst_aff.disp != d0 + 4 * k) continue;
                    if (lanes[i].src0_aff.disp != lanes[h].src0_aff.disp + 4 * k)
                        continue;
                    if (lanes[i].src1_aff.disp != lanes[h].src1_aff.disp + 4 * k)
                        continue;
                    hit = i;
                    break;
                }
                if (hit < 0) { found = 0; break; }
                idx[k] = hit;
            }
            if (!found) continue;

            /* In-place add is fine (load both vectors, then store).  Other
             * 16-byte overlap between dest and a source is not. */
            int64_t s0 = lanes[h].src0_aff.disp, s1 = lanes[h].src1_aff.disp;
            int overlap = 0;
            if (slp_aff_same_terms(&lanes[h].src0_aff, &lanes[h].dst_aff)
                && s0 != d0
                && !(s0 + 16 <= d0 || d0 + 16 <= s0))
                overlap = 1;
            if (slp_aff_same_terms(&lanes[h].src1_aff, &lanes[h].dst_aff)
                && s1 != d0
                && !(s1 + 16 <= d0 || d0 + 16 <= s1))
                overlap = 1;
            if (overlap) continue;

            /* No other mem/call in the span of the 16 matched insts. */
            size_t lo = lanes[idx[0]].store_i, hi = lo;
            for (int k = 0; k < 4; k++) {
                const SlpLane *L = &lanes[idx[k]];
                if (L->store_i < lo) lo = L->store_i;
                if (L->store_i > hi) hi = L->store_i;
                if (L->add_i < lo) lo = L->add_i;
                if (L->add_i > hi) hi = L->add_i;
                if (L->ld0_i < lo) lo = L->ld0_i;
                if (L->ld0_i > hi) hi = L->ld0_i;
                if (L->ld1_i < lo) lo = L->ld1_i;
                if (L->ld1_i > hi) hi = L->ld1_i;
            }
            int dirty = 0;
            for (size_t ii = lo; ii <= hi && !dirty; ii++) {
                int member = 0;
                for (int k = 0; k < 4; k++) {
                    const SlpLane *L = &lanes[idx[k]];
                    if (ii == L->store_i || ii == L->add_i
                        || ii == L->ld0_i || ii == L->ld1_i)
                        member = 1;
                }
                if (member) continue;
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_STORE_PTR || in->op == IR_STORE
                    || in->op == IR_CALL || in->op == IR_ASM
                    || in->is_volatile)
                    dirty = 1;
            }
            if (dirty) continue;

            /* Rewrite: keep insts before the first store of the group,
             * insert VADD there, skip the 16 scalar insts. */
            size_t insert_at = lanes[idx[0]].store_i;
            for (int k = 1; k < 4; k++)
                if (lanes[idx[k]].store_i < insert_at)
                    insert_at = lanes[idx[k]].store_i;
            for (int k = 0; k < 4; k++) {
                const SlpLane *L = &lanes[idx[k]];
                skip[L->store_i] = 1;
                skip[L->add_i] = 1;
                /* Keep a load if something besides this add still uses it
                 * (e.g. p.x += v.x where v.x is also updated later). */
                if (use_cnt[fn->insts.data[L->ld0_i].dst] == 1)
                    skip[L->ld0_i] = 1;
                if (use_cnt[fn->insts.data[L->ld1_i].dst] == 1)
                    skip[L->ld1_i] = 1;
                used[idx[k]] = 1;
                /* Drop sole-use COPY wrappers around the add/loads. */
                const IRInst *st2 = &fn->insts.data[L->store_i];
                IRValue cv = st2->b;
                int hops = 0;
                while (cv >= 0 && cv < nv && udef[cv] >= 0 && hops++ < 8) {
                    const IRInst *d = &fn->insts.data[udef[cv]];
                    if (d->op != IR_COPY) break;
                    skip[udef[cv]] = 1;
                    cv = d->a;
                }
            }
            /* Insert marker: reuse skip value 2 at insert_at to mean
             * "emit VADD, then do not emit the old store". insert_at is
             * already skip=1.  Remember pointers in the head lane. */
            skip[insert_at] = 2;
            /* Stash the head pointers by leaving lanes[h] as the group
             * representative; consume it after the block scan. */
            /* We'll do the rebuild once per function after marking.
             * Store the VADD operands in the skipped store slot by
             * overwriting it in place with VADD (then skip=2 emits it). */
            IRInst *slot = &fn->insts.data[insert_at];
            IRValue dp = lanes[h].dst_ptr;
            IRValue s0p = lanes[h].src0_ptr;
            IRValue s1p = lanes[h].src1_ptr;
            /* Prefer the lane whose dst_off is the group base (head). */
            *slot = opt_make_inst(IR_VADD, dp, s0p, s1p, 4, 16, 1, 0,
                                  lanes[h].loc);
            changed = 1;
        }
    }

    if (changed) {
        IRInstArray out;
        out.cap = fn->insts.len + 4;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));
        for (size_t ii = 0; ii < fn->insts.len; ii++) {
            if (skip[ii] == 1) continue;
            opt_push_inst(&out, fn->insts.data[ii]);
        }
        free(fn->insts.data);
        fn->insts = out;
    }

    free(skip);
    free(use_cnt);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    cfg_free(&cfg);
    return changed;
}

/* Split packed 8-byte struct loads/stores (e.g. SysV 2-int eightbytes after
 * inlining/SROA) into native 4-byte field loads/stores so unpack shifts/truncs
 * and pack shifts/ors disappear and RMW/address folding can fire directly. */
static int match_packed_u64_lo(const IRFunction *fn, const int *udef,
                               const int *def_cnt, const char *is_const,
                               const int64_t *cval, int nv, IRValue v,
                               IRValue *out_v, int *out_is_c, int32_t *out_c) {
    if (v < 0 || v >= nv) return 0;
    if (is_const[v]) {
        if (((uint64_t)cval[v] & 0xFFFFFFFF00000000ULL) != 0) return 0;
        *out_v = -1;
        *out_is_c = 1;
        *out_c = (int32_t)(uint32_t)cval[v];
        return 1;
    }
    if (udef[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->op == IR_ZEXT && d->width == 8 && !d->is_float
        && d->a >= 0 && d->a < nv && def_cnt[d->a] == 1
        && opt_val_width(fn, d->a) == 4 && !opt_val_float(fn, d->a)) {
        *out_v = d->a;
        *out_is_c = 0;
        *out_c = 0;
        return 1;
    }
    return 0;
}

static int match_packed_u64_hi(const IRFunction *fn, const int *udef,
                               const int *def_cnt, const char *is_const,
                               const int64_t *cval, int nv, IRValue v,
                               IRValue *out_v, int *out_is_c, int32_t *out_c) {
    if (v < 0 || v >= nv) return 0;
    if (is_const[v]) {
        if (((uint64_t)cval[v] & 0xFFFFFFFFULL) != 0) return 0;
        *out_v = -1;
        *out_is_c = 1;
        *out_c = (int32_t)((uint64_t)cval[v] >> 32);
        return 1;
    }
    if (udef[v] < 0) return 0;
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->op != IR_SHL || d->width != 8 || d->is_float) return 0;
    if (d->b < 0 || d->b >= nv || !is_const[d->b] || cval[d->b] != 32)
        return 0;
    IRValue z = d->a;
    if (z < 0 || z >= nv || udef[z] < 0) return 0;
    const IRInst *zd = &fn->insts.data[udef[z]];
    if (zd->op == IR_ZEXT && zd->width == 8 && !zd->is_float
        && zd->a >= 0 && zd->a < nv && def_cnt[zd->a] == 1
        && opt_val_width(fn, zd->a) == 4 && !opt_val_float(fn, zd->a)) {
        *out_v = zd->a;
        *out_is_c = 0;
        *out_c = 0;
        return 1;
    }
    return 0;
}

static int opt_split_packed_i64(IRFunction *fn) {
    int nv = fn ? fn->next_value_id : 0;
    if (!fn || nv <= 0 || fn->insts.len == 0) return 0;
    int has_shr32 = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if ((in->op == IR_SHR || in->op == IR_SHL) && !in->is_float && in->width == 8) {
            has_shr32 = 1;
            break;
        }
    }
    if (!has_shr32) return 0;

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    memset(def_cnt, 0, (size_t)nv * sizeof(int));
    memset(is_const, 0, (size_t)nv);
    for (int v = 0; v < nv; v++) udef[v] = -1;

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op)) {
            def_cnt[in->dst]++;
            udef[in->dst] = (int)i;
        }
        if (in->op == IR_CALL) {
            if (in->b >= 0 && in->b < nv) def_cnt[in->b]++;
            if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
            if (in->d >= 0 && in->d < nv) def_cnt[in->d]++;
        } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv) {
            def_cnt[in->c]++;
        }
    }
    for (int v = 0; v < nv; v++) {
        if (def_cnt[v] != 1) {
            udef[v] = -1;
        } else if (udef[v] >= 0) {
            const IRInst *d = &fn->insts.data[udef[v]];
            if (d->op == IR_CONST && !d->is_float) {
                is_const[v] = 1;
                cval[v] = d->imm;
            }
        }
    }

    int *ld_cand = xmalloc((size_t)nv * sizeof(int));
    char *ld_need_lo = xmalloc((size_t)nv);
    char *ld_need_hi = xmalloc((size_t)nv);
    char *ld_lo_u = xmalloc((size_t)nv);
    char *ld_hi_u = xmalloc((size_t)nv);
    int *shr32_of = xmalloc((size_t)nv * sizeof(int));
    memset(ld_need_lo, 0, (size_t)nv);
    memset(ld_need_hi, 0, (size_t)nv);
    memset(ld_lo_u, 0, (size_t)nv);
    memset(ld_hi_u, 0, (size_t)nv);
    for (int v = 0; v < nv; v++) {
        ld_cand[v] = -1;
        shr32_of[v] = -1;
    }

    int any_cand = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LOAD_PTR && in->width == 8 && !in->is_volatile
            && !in->is_float && in->dst >= 0 && in->dst < nv
            && def_cnt[in->dst] == 1 && !opt_val_float(fn, in->dst)) {
            ld_cand[in->dst] = (int)i;
            any_cand = 1;
        }
    }
    if (any_cand) {
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_SHR && in->width == 8 && !in->is_float
                && in->dst >= 0 && in->dst < nv && def_cnt[in->dst] == 1
                && in->a >= 0 && in->a < nv && ld_cand[in->a] >= 0
                && in->b >= 0 && in->b < nv && is_const[in->b] && cval[in->b] == 32) {
                shr32_of[in->dst] = in->a;
            }
        }
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                continue;
            IRValue ops[4];
            int nops = 0;
            if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) ops[nops++] = in->a;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < nv)
                ops[nops++] = in->b;
            if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv)
                ops[nops++] = in->dst;
            if (in->op == IR_RETURN) {
                if (in->c >= 0 && in->c < nv) ops[nops++] = in->c;
                if (in->d >= 0 && in->d < nv) ops[nops++] = in->d;
            }
            for (int oi = 0; oi < nops; oi++) {
                IRValue v = ops[oi];
                if (ld_cand[v] >= 0) {
                    if (in->op == IR_TRUNC && in->width == 4 && !in->is_float
                        && oi == 0 && in->a == v) {
                        ld_need_lo[v] = 1;
                        ld_lo_u[v] = (char)in->is_unsigned;
                    } else if (in->op == IR_SHR && in->dst >= 0 && in->dst < nv
                               && shr32_of[in->dst] == v && oi == 0 && in->a == v) {
                        /* Allowed: feeds shr32_of */
                    } else {
                        ld_cand[v] = -1;
                    }
                }
                if (shr32_of[v] >= 0) {
                    IRValue q = shr32_of[v];
                    if (in->op == IR_TRUNC && in->width == 4 && !in->is_float
                        && oi == 0 && in->a == v) {
                        ld_need_hi[q] = 1;
                        ld_hi_u[q] = (char)in->is_unsigned;
                    } else if (q >= 0 && q < nv) {
                        ld_cand[q] = -1;
                    }
                }
            }
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv) {
                    IRValue v = in->call_callee;
                    if (ld_cand[v] >= 0) ld_cand[v] = -1;
                    if (shr32_of[v] >= 0) ld_cand[shr32_of[v]] = -1;
                }
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue v = in->call_args[k];
                    if (v < 0 || v >= nv) continue;
                    if (ld_cand[v] >= 0) ld_cand[v] = -1;
                    if (shr32_of[v] >= 0) ld_cand[shr32_of[v]] = -1;
                }
            }
        }
        for (int v = 0; v < nv; v++) {
            if (ld_cand[v] >= 0 && !ld_need_lo[v] && !ld_need_hi[v])
                ld_cand[v] = -1;
        }
    }

    /* Check whether this function has any packed 8-byte IR_BOR stores.  When
     * it does not (e.g. union structs copied via raw 8-byte stores), splitting
     * a 2-half 8-byte load into two 4-byte loads can cause partial-width
     * store-to-load forwarding stalls; only split 1-half loads in that case. */
    int has_packed_store = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op != IR_STORE_PTR || in->width != 8 || in->is_volatile
            || in->is_float || in->b < 0 || in->b >= nv || udef[in->b] < 0)
            continue;
        const IRInst *bd = &fn->insts.data[udef[in->b]];
        if (bd->op != IR_BOR || bd->width != 8 || bd->is_float) continue;
        IRValue lv, hv; int lc, hc; int32_t lci, hci;
        if ((match_packed_u64_lo(fn, udef, def_cnt, is_const, cval, nv, bd->a, &lv, &lc, &lci)
             && match_packed_u64_hi(fn, udef, def_cnt, is_const, cval, nv, bd->b, &hv, &hc, &hci)
             && (!lc || !hc))
            || (match_packed_u64_lo(fn, udef, def_cnt, is_const, cval, nv, bd->b, &lv, &lc, &lci)
                && match_packed_u64_hi(fn, udef, def_cnt, is_const, cval, nv, bd->a, &hv, &hc, &hci)
                && (!lc || !hc))) {
            has_packed_store = 1;
            break;
        }
    }

    int *lo_map = xmalloc((size_t)nv * sizeof(int));
    int *hi_map = xmalloc((size_t)nv * sizeof(int));
    int any_split = has_packed_store;
    for (int v = 0; v < nv; v++) {
        lo_map[v] = -1;
        hi_map[v] = -1;
        if (ld_cand[v] >= 0) {
            if (!has_packed_store && ld_need_lo[v] && ld_need_hi[v]) {
                ld_cand[v] = -1;
                continue;
            }
            if (ld_need_lo[v]) {
                lo_map[v] = fn->next_value_id++;
                opt_set_value_meta(fn, lo_map[v], 4, ld_lo_u[v], 0);
            }
            if (ld_need_hi[v]) {
                hi_map[v] = fn->next_value_id++;
                opt_set_value_meta(fn, hi_map[v], 4, ld_hi_u[v], 0);
            }
            any_split = 1;
        }
    }

    if (!any_split) {
        free(def_cnt); free(udef); free(is_const); free(cval);
        free(ld_cand); free(ld_need_lo); free(ld_need_hi);
        free(ld_lo_u); free(ld_hi_u); free(shr32_of);
        free(lo_map); free(hi_map);
        return 0;
    }

    IRInstArray out;
    out.data = xmalloc((fn->insts.len + 64) * sizeof(IRInst));
    out.len = 0;
    out.cap = fn->insts.len + 64;
    int changed = 0;

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst in = fn->insts.data[i];
        if (in.op == IR_LOAD_PTR && in.dst >= 0 && in.dst < nv
            && ld_cand[in.dst] == (int)i) {
            IRValue q = in.dst;
            if (lo_map[q] >= 0) {
                opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, lo_map[q], in.a,
                                                  -1, 0, 4, ld_lo_u[q], 0, in.loc));
            }
            if (hi_map[q] >= 0) {
                IRValue c4 = fn->next_value_id++;
                IRValue p4 = fn->next_value_id++;
                opt_set_value_meta(fn, c4, 8, 1, 0);
                opt_set_value_meta(fn, p4, 8, 1, 0);
                opt_push_inst(&out, opt_make_inst(IR_CONST, c4, -1, -1, 4,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_ADD, p4, in.a, c4, 0,
                                                  8, 1, 0, in.loc));
                opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, hi_map[q], p4,
                                                  -1, 0, 4, ld_hi_u[q], 0, in.loc));
            }
            changed = 1;
            continue;
        }
        if (in.op == IR_TRUNC && in.width == 4 && !in.is_float
            && in.a >= 0 && in.a < nv) {
            if (ld_cand[in.a] >= 0 && lo_map[in.a] >= 0) {
                opt_push_inst(&out, opt_make_inst(IR_COPY, in.dst, lo_map[in.a],
                                                  -1, 0, 4, in.is_unsigned, 0, in.loc));
                changed = 1;
                continue;
            }
            if (shr32_of[in.a] >= 0 && ld_cand[shr32_of[in.a]] >= 0
                && hi_map[shr32_of[in.a]] >= 0) {
                opt_push_inst(&out, opt_make_inst(IR_COPY, in.dst, hi_map[shr32_of[in.a]],
                                                  -1, 0, 4, in.is_unsigned, 0, in.loc));
                changed = 1;
                continue;
            }
        }
        if (in.op == IR_STORE_PTR && in.width == 8 && !in.is_volatile
            && !in.is_float && in.b >= 0 && in.b < nv && udef[in.b] >= 0) {
            const IRInst *bd = &fn->insts.data[udef[in.b]];
            if (bd->op == IR_BOR && bd->width == 8 && !bd->is_float) {
                IRValue lv = -1, hv = -1; int lc = 0, hc = 0; int32_t lci = 0, hci = 0;
                int matched = 0;
                if (match_packed_u64_lo(fn, udef, def_cnt, is_const, cval, nv, bd->a, &lv, &lc, &lci)
                    && match_packed_u64_hi(fn, udef, def_cnt, is_const, cval, nv, bd->b, &hv, &hc, &hci)
                    && (!lc || !hc)) {
                    matched = 1;
                } else if (match_packed_u64_lo(fn, udef, def_cnt, is_const, cval, nv, bd->b, &lv, &lc, &lci)
                           && match_packed_u64_hi(fn, udef, def_cnt, is_const, cval, nv, bd->a, &hv, &hc, &hci)
                           && (!lc || !hc)) {
                    matched = 1;
                }
                if (matched) {
                    if (lc) {
                        lv = fn->next_value_id++;
                        opt_set_value_meta(fn, lv, 4, 0, 0);
                        opt_push_inst(&out, opt_make_inst(IR_CONST, lv, -1, -1,
                                                          (int64_t)lci, 4, 0, 0, in.loc));
                    }
                    if (hc) {
                        hv = fn->next_value_id++;
                        opt_set_value_meta(fn, hv, 4, 0, 0);
                        opt_push_inst(&out, opt_make_inst(IR_CONST, hv, -1, -1,
                                                          (int64_t)hci, 4, 0, 0, in.loc));
                    }
                    IRValue c4 = fn->next_value_id++;
                    IRValue p4 = fn->next_value_id++;
                    opt_set_value_meta(fn, c4, 8, 1, 0);
                    opt_set_value_meta(fn, p4, 8, 1, 0);
                    opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1, in.a, lv,
                                                      0, 4, 0, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_CONST, c4, -1, -1, 4,
                                                      8, 1, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_ADD, p4, in.a, c4, 0,
                                                      8, 1, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_STORE_PTR, -1, p4, hv,
                                                      0, 4, 0, 0, in.loc));
                    changed = 1;
                    continue;
                }
            }
        }
        opt_push_inst(&out, in);
    }

    free(fn->insts.data);
    fn->insts = out;

    free(def_cnt); free(udef); free(is_const); free(cval);
    free(ld_cand); free(ld_need_lo); free(ld_need_hi);
    free(ld_lo_u); free(ld_hi_u); free(shr32_of);
    free(lo_map); free(hi_map);
    return changed;
}

/* Un-pin non-address-taken scalar allocas in computed-goto functions (no
 * setjmp/longjmp/asm) so mem2reg promotes them to SSA registers now that CFG
 * links IR_JMP_PTR to all IR_LADDR target blocks. */
static void opt_unpin_cgoto_scalars(IRFunction *fn) {
    int nv = fn ? fn->next_value_id : 0;
    if (!fn || nv <= 0 || fn->insts.len == 0) return;
    int has_jmp_ptr = 0, has_laddr = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_JMP_PTR) has_jmp_ptr = 1;
        else if (in->op == IR_LADDR) has_laddr = 1;
        else if (in->op == IR_LONGJMP || in->op == IR_ASM) return;
        else if (in->op == IR_CALL && in->call_name) {
            if (strcmp(in->call_name, "setjmp") == 0
                || strcmp(in->call_name, "_setjmp") == 0
                || strcmp(in->call_name, "__builtin_setjmp") == 0
                || strcmp(in->call_name, "sigsetjmp") == 0
                || strcmp(in->call_name, "longjmp") == 0
                || strcmp(in->call_name, "_longjmp") == 0
                || strcmp(in->call_name, "__builtin_longjmp") == 0)
                return;
        }
    }
    if (!has_jmp_ptr || !has_laddr) return;

    char *cand = xmalloc((size_t)nv);
    int *aw = xmalloc((size_t)nv * sizeof(int));
    int *af = xmalloc((size_t)nv * sizeof(int));
    memset(cand, 0, (size_t)nv);
    memset(aw, 0, (size_t)nv * sizeof(int));
    memset(af, 0, (size_t)nv * sizeof(int));

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv
            && in->alloca_bytes > 0 && in->alloca_bytes == in->width
            && (in->width == 1 || in->width == 2 || in->width == 4 || in->width == 8)
            && in->imm < 32 && !opt_val_is_ld(fn, in->dst)
            && opt_val_float(fn, in->dst) != 4) {
            cand[in->dst] = 1;
            aw[in->dst] = in->width;
            af[in->dst] = opt_val_float(fn, in->dst);
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA || in->op == IR_LABEL || in->op == IR_BR
            || in->op == IR_DBG_VALUE)
            continue;
        if (in->op == IR_LOAD && in->a >= 0 && in->a < nv && cand[in->a]) {
            if (in->is_volatile || in->width != aw[in->a]
                || opt_val_float(fn, in->dst) != af[in->a])
                cand[in->a] = 0;
            continue;
        }
        if (in->op == IR_STORE && in->a >= 0 && in->a < nv && cand[in->a]) {
            if (in->is_volatile || in->width != aw[in->a]
                || opt_val_float(fn, in->b) != af[in->a])
                cand[in->a] = 0;
            if (in->b >= 0 && in->b < nv) cand[in->b] = 0;
            continue;
        }
        if (in->a >= 0 && in->a < nv) cand[in->a] = 0;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            cand[in->b] = 0;
        if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv)
            cand[in->dst] = 0;
        if (in->op == IR_RETURN) {
            if (in->c >= 0 && in->c < nv) cand[in->c] = 0;
            if (in->d >= 0 && in->d < nv) cand[in->d] = 0;
        }
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                cand[in->call_callee] = 0;
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv) cand[av] = 0;
            }
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv && cand[in->dst])
            in->alloca_bytes = 0;
    }
    free(cand);
    free(aw);
    free(af);
}

/* Rewrite signed power-of-2 DIV/MOD on a proven non-negative 32-bit loop
 * induction variable (`i = c >= 0; i += 1; while (i < limit)`) into unsigned
 * SHR/BAND (e.g. `i % 256` -> `i & 255`).  Sound even under wraparound because
 * `INT_MAX < limit` is impossible for any signed 32-bit `limit`. */
static int opt_nonneg_iv_divmod(IRFunction *fn) {
    int nv = fn ? fn->next_value_id : 0;
    if (!fn || nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn))
        return 0;
    int has_sdiv = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if ((in->op == IR_DIV || in->op == IR_MOD) && !in->is_float && !in->is_unsigned) {
            has_sdiv = 1;
            break;
        }
    }
    if (!has_sdiv) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    if (cfg.num < 2) { cfg_free(&cfg); return 0; }

    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    memset(inst_blk, 0, fn->insts.len * sizeof(int));
    for (size_t bi = 0; bi < cfg.num; bi++) {
        for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++)
            inst_blk[ii] = (int)bi;
    }

    char *in_loop = xmalloc(cfg.num);
    int *stk = xmalloc(cfg.num * sizeof(int));
    int changed = 0;

    for (size_t li = 0; li < cfg.num; li++) {
        const CFGBlock *lb = &cfg.blocks[li];
        for (size_t si = 0; si < lb->num_succs; si++) {
            int h = lb->succs[si];
            if (h < 0 || (size_t)h >= cfg.num || !domtree_dominates(&dt, h, (int)li))
                continue;

            /* Collect natural loop blocks for backedge li -> h. */
            memset(in_loop, 0, cfg.num);
            in_loop[h] = 1;
            size_t sp = 0;
            if (!in_loop[li]) { in_loop[li] = 1; stk[sp++] = (int)li; }
            while (sp > 0) {
                int cur = stk[--sp];
                const CFGBlock *cb = &cfg.blocks[cur];
                for (size_t pi = 0; pi < cb->num_preds; pi++) {
                    int p = cb->preds[pi];
                    if (p >= 0 && (size_t)p < cfg.num && !in_loop[p]) {
                        in_loop[p] = 1;
                        stk[sp++] = p;
                    }
                }
            }

            /* Check whether the backedge latch li (bottom-tested) or header h
             * guards loop continuation with signed 32-bit `v < limit`. */
            IRValue guard_v = -1;
            const CFGBlock *gb = &cfg.blocks[li];
            if (gb->end > gb->start) {
                const IRInst *last = &fn->insts.data[gb->end - 1];
                if (last->op == IR_CBR && last->a >= 0 && last->a < nv
                    && udef[last->a] >= 0) {
                    const IRInst *cmp = &fn->insts.data[udef[last->a]];
                    if (cmp->op == IR_LT && !cmp->is_unsigned && !cmp->is_float
                        && cmp->width == 4 && cmp->a >= 0 && cmp->a < nv
                        && last->imm == cfg.blocks[h].label) {
                        guard_v = cmp->a;
                    }
                }
            }
            if (guard_v < 0 && cfg.blocks[h].end > cfg.blocks[h].start) {
                const IRInst *last = &fn->insts.data[cfg.blocks[h].end - 1];
                if (last->op == IR_CBR && last->a >= 0 && last->a < nv
                    && udef[last->a] >= 0) {
                    const IRInst *cmp = &fn->insts.data[udef[last->a]];
                    if (cmp->op == IR_LT && !cmp->is_unsigned && !cmp->is_float
                        && cmp->width == 4 && cmp->a >= 0 && cmp->a < nv) {
                        int tb = cfg_find_label(&cfg, last->imm);
                        if (tb >= 0 && (size_t)tb < cfg.num && in_loop[tb])
                            guard_v = cmp->a;
                    }
                }
            }
            if (guard_v < 0) continue;

            /* Identify phi_i: either guard_v itself (header-tested or post-upd)
             * or the phi updated by `guard_v = ADD(phi_i, 1)`. */
            IRValue phi_i = guard_v;
            if (def_cnt[phi_i] == 1 && udef[phi_i] >= 0) {
                const IRInst *gd = &fn->insts.data[udef[phi_i]];
                if (gd->op == IR_ADD && !gd->is_float && gd->width == 4) {
                    if (gd->a >= 0 && gd->a < nv && gd->b >= 0 && gd->b < nv
                        && is_const[gd->b] && cval[gd->b] == 1)
                        phi_i = gd->a;
                    else if (gd->b >= 0 && gd->b < nv && gd->a >= 0 && gd->a < nv
                             && is_const[gd->a] && cval[gd->a] == 1)
                        phi_i = gd->b;
                }
            }
            if (phi_i < 0 || phi_i >= nv || def_cnt[phi_i] != 2
                || opt_val_width(fn, phi_i) != 4 || opt_val_float(fn, phi_i))
                continue;

            /* Verify the 2 defs of phi_i: one dominating const >= 0 outside
             * the loop, one `phi_i = COPY(ADD(phi_i, 1))` inside the loop. */
            int init_ok = 0, step_ok = 0;
            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->dst != phi_i || opt_op_vec_store(in->op)) continue;
                int blk = inst_blk[ii];
                if (!in_loop[blk]) {
                    if (domtree_dominates(&dt, blk, h)) {
                        if (in->op == IR_CONST && !in->is_float
                            && in->imm >= 0 && in->imm <= 0x7fffffffLL)
                            init_ok = 1;
                        else if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                                 && is_const[in->a] && cval[in->a] >= 0
                                 && cval[in->a] <= 0x7fffffffLL)
                            init_ok = 1;
                    }
                } else {
                    if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                        && udef[in->a] >= 0) {
                        const IRInst *ad = &fn->insts.data[udef[in->a]];
                        if (ad->op == IR_ADD && !ad->is_float && ad->width == 4) {
                            if ((ad->a == phi_i && ad->b >= 0 && ad->b < nv
                                 && is_const[ad->b] && cval[ad->b] == 1)
                                || (ad->b == phi_i && ad->a >= 0 && ad->a < nv
                                    && is_const[ad->a] && cval[ad->a] == 1))
                                step_ok = 1;
                        }
                    }
                }
            }
            if (!init_ok || !step_ok) continue;

            /* Rewrite signed pow2 IR_DIV/IR_MOD(phi_i, 2^k) in the loop! */
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                    IRInst *in = &fn->insts.data[ii];
                    if ((in->op != IR_DIV && in->op != IR_MOD) || in->is_unsigned
                        || in->is_float || in->width != 4)
                        continue;
                    if (in->a != phi_i || in->b < 0 || in->b >= nv
                        || !is_const[in->b])
                        continue;
                    int64_t dv = cval[in->b];
                    if (dv < 2 || dv > 0x40000000LL) continue;
                    uint64_t du = (uint64_t)dv;
                    if ((du & (du - 1)) != 0) continue;
                    in->is_unsigned = 1;
                    changed = 1;
                }
            }
        }
    }

    free(stk);
    free(in_loop);
    free(inst_blk);
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    domtree_free(&dt);
    cfg_free(&cfg);
    return changed;
}

static int opt_is_ifconv_pure(const IRInst *in) {
    if (!in || in->is_float || in->is_volatile || in->dst < 0) return 0;
    if (in->width != 1 && in->width != 2 && in->width != 4 && in->width != 8)
        return 0;
    switch (in->op) {
    case IR_CONST:
    case IR_COPY:
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_ROL:
    case IR_NEG: case IR_BNOT:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_SELECT:
        return 1;
    default:
        return 0;
    }
}

static int opt_ifconv_parse_arm(const IRFunction *fn, const CFGBlock *blk,
                                const int *def_cnt, int nv,
                                size_t *pure_idx, int *npure_out,
                                IRValue *phi_dst, IRValue *phi_val,
                                int *nphi_out) {
    size_t start = blk->start;
    size_t end = blk->end;
    if (start < end && fn->insts.data[start].op == IR_LABEL) start++;
    if (end > start) {
        IROpcode lop = fn->insts.data[end - 1].op;
        if (lop == IR_BR) {
            end--;
        } else if (lop == IR_CBR || lop == IR_BR_TABLE || lop == IR_JMP_PTR
                   || lop == IR_RETURN) {
            return 0;
        }
    }
    int npure = 0, nphi = 0;
    for (size_t i = start; i < end; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_DBG_VALUE) continue;
        if (in->op == IR_COPY && in->dst >= 0 && in->dst < nv
            && in->a >= 0 && in->a < nv && def_cnt[in->dst] >= 2) {
            int w = opt_val_width(fn, in->dst);
            if ((w != 4 && w != 8) || opt_val_float(fn, in->dst)
                || opt_val_float(fn, in->a))
                return 0;
            for (int k = 0; k < nphi; k++)
                if (phi_dst[k] == in->dst) return 0;
            if (nphi >= 2) return 0;
            phi_dst[nphi] = in->dst;
            phi_val[nphi] = in->a;
            nphi++;
        } else if (nphi == 0 && opt_is_ifconv_pure(in)
                   && in->dst >= 0 && in->dst < nv && def_cnt[in->dst] == 1) {
            if (npure >= 4) return 0;
            pure_idx[npure++] = i;
        } else {
            return 0;
        }
    }
    if (nphi == 0) return 0;
    /* Ensure no pure temp defined in this arm escapes outside the arm. */
    for (int p = 0; p < npure; p++) {
        IRValue tv = fn->insts.data[pure_idx[p]].dst;
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (i >= blk->start && i < blk->end) continue;
            const IRInst *u = &fn->insts.data[i];
            if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                continue;
            if (u->op != IR_ADDR && u->a == tv) return 0;
            if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM && u->b == tv)
                return 0;
            if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c == tv) return 0;
            if (u->op == IR_RETURN && u->d == tv) return 0;
            if (opt_op_vec_store(u->op) && u->dst == tv) return 0;
            if (u->op == IR_CALL || u->op == IR_ASM) {
                if (u->op == IR_CALL && u->call_callee == tv) return 0;
                for (int k = 0; k < u->call_nargs; k++)
                    if (u->call_args[k] == tv) return 0;
            }
        }
    }
    *npure_out = npure;
    *nphi_out = nphi;
    return 1;
}

static int opt_ifconv_rare_mask_condition(const IRFunction *fn,
                                          const int *udef,
                                          const char *is_const,
                                          const int64_t *cval,
                                          IRValue cond) {
    if (cond < 0 || cond >= fn->next_value_id || udef[cond] < 0) return 0;
    /* Peel COPY/ZEXT/SEXT/TRUNC so bool widen/narrow and compare-elim's
     * CBR(BAND) still match (i & mask) == 0. */
    IRValue c = cond;
    const IRInst *node = &fn->insts.data[udef[c]];
    for (int hop = 0; hop < 4 && c >= 0 && c < fn->next_value_id
         && udef[c] >= 0; hop++) {
        const IRInst *d = &fn->insts.data[udef[c]];
        if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
            || d->op == IR_TRUNC) {
            c = d->a;
            continue;
        }
        node = d;
        break;
    }
    IRValue mask_side = -1;
    if (node->op == IR_BAND) {
        /* CBR(BAND(x,m)) after compare-elim — true when nonzero. */
        mask_side = c;
    } else if (node->op == IR_EQ || node->op == IR_NE) {
        if (node->a >= 0 && node->a < fn->next_value_id && is_const[node->a]
            && cval[node->a] == 0)
            mask_side = node->b;
        else if (node->b >= 0 && node->b < fn->next_value_id && is_const[node->b]
                 && cval[node->b] == 0)
            mask_side = node->a;
        else
            return 0;
        for (int hop = 0; hop < 4 && mask_side >= 0
             && mask_side < fn->next_value_id && udef[mask_side] >= 0; hop++) {
            const IRInst *d = &fn->insts.data[udef[mask_side]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                mask_side = d->a;
                continue;
            }
            break;
        }
    } else {
        return 0;
    }
    if (mask_side < 0 || mask_side >= fn->next_value_id
        || udef[mask_side] < 0)
        return 0;
    const IRInst *band = &fn->insts.data[udef[mask_side]];
    if (band->op != IR_BAND || (band->width != 4 && band->width != 8))
        return 0;
    IRValue mask = -1;
    if (band->a >= 0 && band->a < fn->next_value_id && is_const[band->a])
        mask = band->a;
    else if (band->b >= 0 && band->b < fn->next_value_id && is_const[band->b])
        mask = band->b;
    if (mask < 0 || cval[mask] <= 0) return 0;
    uint64_t m = (uint64_t)cval[mask];
    return (m & (m + 1)) == 0;
}

/* If-conversion: convert small pure GP scalar triangles (always) and tiny
 * diamonds (when allow_diamond != 0) into branchless IR_SELECT (cmov/csel). */

/* Rewrite abs if-converted as SELECT(NEG(x), x, x<0) into the branchless
 * form `(x ^ s) - s` with s = x >>> (bits-1).  Avoids a codegen hazard where
 * fused cmp+cmov sees a coalesced in-place neg of the compare operand. */
static int opt_select_abs(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *sel = &fn->insts.data[i];
        if (sel->op != IR_SELECT || sel->is_float) continue;
        if (sel->width != 4 && sel->width != 8) continue;
        if (sel->a < 0 || sel->b < 0 || sel->c < 0) continue;
        if (sel->a >= nv || sel->b >= nv || sel->c >= nv) continue;
        if (udef[sel->c] < 0 || def_cnt[sel->c] != 1) continue;
        IRInst *cmp = &fn->insts.data[udef[sel->c]];
        IRValue x = -1;
        int lt_true_is_neg = 1;
        if (cmp->op == IR_LT && !cmp->is_float) {
            if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b] && cval[cmp->b] == 0
                && !is_const[cmp->a])
                x = cmp->a;
            else if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a] && cval[cmp->a] == 0
                     && !is_const[cmp->b]) {
                x = cmp->b;
                lt_true_is_neg = 0;
            } else
                continue;
        } else if (cmp->op == IR_GE && !cmp->is_float
                   && cmp->b >= 0 && cmp->b < nv && is_const[cmp->b] && cval[cmp->b] == 0
                   && !is_const[cmp->a]) {
            x = cmp->a;
            lt_true_is_neg = 0;
        } else
            continue;

        for (int hop = 0; hop < 4 && x >= 0 && x < nv && udef[x] >= 0; hop++) {
            IRInst *d = &fn->insts.data[udef[x]];
            if (d->op != IR_COPY || d->a < 0) break;
            x = d->a;
        }
        if (x < 0 || x >= nv) continue;

        IRValue neg_v = lt_true_is_neg ? sel->a : sel->b;
        IRValue id_v = lt_true_is_neg ? sel->b : sel->a;
        /* udef is -2 for multi-def slots; walk back to the COPY preceding SELECT. */
        IRValue id = id_v;
        for (size_t j = i; j > 0; ) {
            j--;
            IRInst *d = &fn->insts.data[j];
            if (d->dst != id_v) continue;
            if (d->op == IR_COPY && d->a >= 0) { id = d->a; break; }
            break;
        }
        for (int hop = 0; hop < 4 && id >= 0 && id < nv && udef[id] >= 0; hop++) {
            IRInst *d = &fn->insts.data[udef[id]];
            if (d->op != IR_COPY || d->a < 0) break;
            id = d->a;
        }
        if (id != x) continue;
        if (neg_v < 0 || neg_v >= nv || udef[neg_v] < 0) continue;
        IRInst *neg = &fn->insts.data[udef[neg_v]];
        if (neg->op != IR_NEG || neg->is_float) continue;
        IRValue neg_a = neg->a;
        for (int hop = 0; hop < 4 && neg_a >= 0 && neg_a < nv && udef[neg_a] >= 0; hop++) {
            IRInst *d = &fn->insts.data[udef[neg_a]];
            if (d->op != IR_COPY || d->a < 0) break;
            neg_a = d->a;
        }
        if (neg_a != x) continue;

        int bits = sel->width * 8;
        int uns = 0;
        SourceLoc loc = sel->loc;
        IRValue kc = fn->next_value_id++;
        IRValue sh = fn->next_value_id++;
        IRValue xo = fn->next_value_id++;
        opt_set_value_meta(fn, kc, sel->width, uns, 0);
        opt_set_value_meta(fn, sh, sel->width, uns, 0);
        opt_set_value_meta(fn, xo, sel->width, uns, 0);

        IRInstArray out;
        out.cap = fn->insts.len + 8;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));
        for (size_t j = 0; j < fn->insts.len; j++) {
            if (j == i) {
                opt_push_inst(&out, opt_make_inst(IR_CONST, kc, -1, -1, bits - 1,
                                                  sel->width, uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_SHR, sh, x, kc, 0,
                                                  sel->width, uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_BXOR, xo, x, sh, 0,
                                                  sel->width, uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_SUB, sel->dst, xo, sh, 0,
                                                  sel->width, uns, 0, loc));
            } else {
                opt_push_inst(&out, fn->insts.data[j]);
            }
        }
        free(fn->insts.data);
        fn->insts = out;
        changed = 1;
        break;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

static int opt_if_convert(IRFunction *fn, int allow_diamond) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len == 0
        || fn_has_nonlocal_cf(fn))
        return 0;
    int total_changed = 0;

    for (int iter = 0; iter < 16; iter++) {
        int nv = fn->next_value_id;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        if (cfg.num < 3) { cfg_free(&cfg); break; }

        DomTree dt;
        domtree_build_idom(&dt, &cfg);

        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
        memset(inst_blk, 0, fn->insts.len * sizeof(int));
        for (size_t bi = 0; bi < cfg.num; bi++) {
            for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++)
                inst_blk[ii] = (int)bi;
        }

        char *is_ovf_val = xmalloc((size_t)nv);
        memset(is_ovf_val, 0, (size_t)nv);
        for (size_t oi = 0; oi < fn->insts.len; oi++) {
            const IRInst *ov = &fn->insts.data[oi];
            if (ir_op_with_overflow(ov->op) && ov->c >= 0 && ov->c < nv)
                is_ovf_val[ov->c] = 1;
        }

        int did_one = 0;
        for (size_t bi = 0; bi < cfg.num && !did_one; bi++) {
            const CFGBlock *b0 = &cfg.blocks[bi];
            if (b0->end <= b0->start) continue;
            const IRInst *cbr = &fn->insts.data[b0->end - 1];
            if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
            if (opt_val_float(fn, cbr->a)) continue;
            /* Never if-convert overflow-flag branches: codegen fuses ADDO/SUBO/
             * MULO + CBR directly into jo/jc, which is much faster than seto+cmov. */
            if (is_ovf_val[cbr->a]) continue;
            /* A masked-zero test such as (i & 1023) == 0 is a predictable,
             * infrequent side path. Preserve its branch instead of forcing a
             * cmov on every iteration (matches gcc; same policy at -O1/-O2). */
            if (opt_ifconv_rare_mask_condition(fn, udef, is_const, cval, cbr->a))
                continue;

            int bt = cfg_find_label(&cfg, cbr->imm);
            int bf = cfg_find_label(&cfg, cbr->b);
            if (bt < 0 || bf < 0 || bt == bf || bt == (int)bi || bf == (int)bi)
                continue;

            int is_diamond = 0, is_tri = 0, arm_is_true = 0, tri_shared_arm = 0;
            int join = -1;
            size_t pt[4], pf[4];
            int npt = 0, npf = 0;
            IRValue pdt[2], pvt[2], pdf[2], pvf[2];
            int nphit = 0, nphif = 0;

            /* Tiny diamond if-conversion.  Budget is 3 non-const pure ops at
             * -O1; -O2 allows 5 so patterns like (a<b)?b+(i&7):a^(i&15) become
             * cmov instead of a pair of rel32 branches.  Heavier diamonds still
             * stay branched — speculative short paths can beat long cmov chains. */
            if (allow_diamond && bt != cfg.entry && bf != cfg.entry
                && cfg.blocks[bt].num_preds == 1 && cfg.blocks[bf].num_preds == 1
                && cfg.blocks[bt].num_succs == 1 && cfg.blocks[bf].num_succs == 1
                && cfg.blocks[bt].succs[0] == cfg.blocks[bf].succs[0]) {
                join = cfg.blocks[bt].succs[0];
                if (join >= 0 && join != bt && join != bf
                    && cfg.blocks[join].label >= 0
                    && opt_ifconv_parse_arm(fn, &cfg.blocks[bt], def_cnt, nv,
                                            pt, &npt, pdt, pvt, &nphit)
                    && opt_ifconv_parse_arm(fn, &cfg.blocks[bf], def_cnt, nv,
                                            pf, &npf, pdf, pvf, &nphif)
                    && nphit == nphif) {
                    int real_ops = 0;
                    for (int p = 0; p < npt; p++)
                        if (fn->insts.data[pt[p]].op != IR_CONST) real_ops++;
                    for (int p = 0; p < npf; p++)
                        if (fn->insts.data[pf[p]].op != IR_CONST) real_ops++;
                    if (real_ops <= (g_opt_o2_mode ? 5 : 3)) {
                        IRValue matched_vf[2] = {-1, -1};
                        int all_match = 1;
                        for (int k = 0; k < nphit; k++) {
                            int found = 0;
                            for (int m = 0; m < nphif; m++) {
                                if (pdf[m] == pdt[k]) {
                                    matched_vf[k] = pvf[m];
                                    found = 1;
                                    break;
                                }
                            }
                            if (!found) { all_match = 0; break; }
                        }
                        if (all_match) {
                            for (int k = 0; k < nphit; k++) pvf[k] = matched_vf[k];
                            is_diamond = 1;
                        }
                    }
                }
            }
            if (!is_diamond) {
                int arm = -1;
                if (bt != cfg.entry && cfg.blocks[bt].num_succs == 1
                    && cfg.blocks[bt].succs[0] == bf) {
                    arm = bt; join = bf; arm_is_true = 1;
                } else if (bf != cfg.entry && cfg.blocks[bf].num_succs == 1
                           && cfg.blocks[bf].succs[0] == bt) {
                    arm = bf; join = bt; arm_is_true = 0;
                }
                if (arm >= 0 && join >= 0 && cfg.blocks[join].label >= 0
                    && opt_ifconv_parse_arm(fn, &cfg.blocks[arm], def_cnt, nv,
                                            pt, &npt, pdt, pvt, &nphit)) {
                    int shared = (cfg.blocks[arm].num_preds > 1);
                    if (!shared || (npt <= 2 && nphit <= 2)) {
                        /* Verify each phi_dst already has a dominating def at b0. */
                        int dom_ok = 1;
                        for (int k = 0; k < nphit && dom_ok; k++) {
                            IRValue pv = pdt[k];
                            int has_dom = 0;
                            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                                const IRInst *d = &fn->insts.data[ii];
                                if (d->dst != pv || opt_op_vec_store(d->op)) continue;
                                int db = inst_blk[ii];
                                if ((db == (int)bi && ii < b0->end - 1)
                                    || (db != (int)bi && domtree_dominates(&dt, db, (int)bi))) {
                                    has_dom = 1;
                                    break;
                                }
                            }
                            if (!has_dom) dom_ok = 0;
                        }
                        if (dom_ok) {
                            is_tri = 1;
                            tri_shared_arm = shared;
                        }
                    }
                }
            }

            if (!is_diamond && !is_tri) continue;

            /* O2: `if (byte != imm) diff = zext(byte) - imm; else diff = 0`
             * is only consumed as a zero test.  A cmov of that difference is
             * slower than leaving the compare as a branch. */
            if (g_opt_o2_mode && is_diamond && nphit == 1) {
                IRValue diff = -1, zero = -1;
                if (pvt[0] >= 0 && pvt[0] < nv && is_const[pvt[0]] && cval[pvt[0]] == 0) {
                    zero = pvt[0]; diff = pvf[0];
                } else if (pvf[0] >= 0 && pvf[0] < nv && is_const[pvf[0]] && cval[pvf[0]] == 0) {
                    zero = pvf[0]; diff = pvt[0];
                }
                const IRInst *sub = (diff >= 0 && diff < nv && udef[diff] >= 0)
                                    ? &fn->insts.data[udef[diff]] : NULL;
                const IRInst *cond = (cbr->a >= 0 && cbr->a < nv && udef[cbr->a] >= 0)
                                     ? &fn->insts.data[udef[cbr->a]] : NULL;
                if (zero >= 0 && sub && sub->op == IR_SUB && !sub->is_float
                    && cond && (cond->op == IR_EQ || cond->op == IR_NE)
                    && !cond->is_float) {
                    int64_t imm = -1;
                    IRValue var = -1;
                    if (sub->b >= 0 && sub->b < nv && is_const[sub->b]) {
                        imm = cval[sub->b]; var = sub->a;
                    } else if (sub->a >= 0 && sub->a < nv && is_const[sub->a]) {
                        imm = cval[sub->a]; var = sub->b;
                    }
                    IRValue cr = -1;
                    if (cond->b >= 0 && cond->b < nv && is_const[cond->b]
                        && cval[cond->b] == imm)
                        cr = cond->a;
                    else if (cond->a >= 0 && cond->a < nv && is_const[cond->a]
                             && cval[cond->a] == imm)
                        cr = cond->b;
                    int same = 0;
                    for (int hop = 0; hop < 4 && cr >= 0 && var >= 0; hop++) {
                        if (cr == var) { same = 1; break; }
                        if (udef[cr] < 0) break;
                        const IRInst *ex = &fn->insts.data[udef[cr]];
                        if (ex->op != IR_COPY && ex->op != IR_SEXT && ex->op != IR_ZEXT)
                            break;
                        cr = ex->a;
                    }
                    if (imm >= 0 && imm <= 127 && same)
                        continue;
                }
            }

            /* Rewrite b0: hoist pure arm insts before CBR, emit IR_SELECT +
             * phi COPYs, replace CBR with BR join. */
            IRValue cond_v = cbr->a;
            SourceLoc cbr_loc = cbr->loc;
            int join_lbl = cfg.blocks[join].label;

            IRInstArray out;
            out.data = xmalloc((fn->insts.len + 24) * sizeof(IRInst));
            out.len = 0;
            out.cap = fn->insts.len + 24;

            opt_push_range(&out, fn->insts.data, b0->end - 1);

            if (tri_shared_arm) {
                /* Clone arm pure ops with fresh SSA ids so original arm stays
                 * valid for its other predecessors. */
                IRValue old_t[4], new_t[4];
                for (int p = 0; p < npt; p++) {
                    IRInst cl = fn->insts.data[pt[p]];
                    old_t[p] = cl.dst;
                    new_t[p] = fn->next_value_id++;
                    opt_set_value_meta(fn, new_t[p], opt_val_width(fn, old_t[p]),
                                       opt_val_unsigned(fn, old_t[p]), 0);
                    cl.dst = new_t[p];
                    for (int q = 0; q < p; q++) {
                        if (cl.a == old_t[q]) cl.a = new_t[q];
                        if (cl.b == old_t[q]) cl.b = new_t[q];
                        if (cl.op == IR_SELECT && cl.c == old_t[q]) cl.c = new_t[q];
                    }
                    opt_push_inst(&out, cl);
                }
                for (int k = 0; k < nphit; k++) {
                    for (int q = 0; q < npt; q++) {
                        if (pvt[k] == old_t[q]) { pvt[k] = new_t[q]; break; }
                    }
                }
            } else {
                for (int p = 0; p < npt; p++)
                    opt_push_inst(&out, fn->insts.data[pt[p]]);
            }
            if (is_diamond) {
                for (int p = 0; p < npf; p++)
                    opt_push_inst(&out, fn->insts.data[pf[p]]);
            }

            IRValue sel_v[2] = {-1, -1};
            int sel_skip[2] = {0, 0};
            for (int k = 0; k < nphit; k++) {
                IRValue pv = pdt[k];
                int pw = opt_val_width(fn, pv);
                int pu = opt_val_unsigned(fn, pv);
                IRValue tv = is_diamond ? pvt[k] : (arm_is_true ? pvt[k] : pv);
                IRValue fv = is_diamond ? pvf[k] : (arm_is_true ? pv : pvt[k]);
                /* Elide no-op round-trip where `pv` and `oth` hold the exact
                 * same value at b0's end (either `oth = COPY pv`, `pv = COPY oth`,
                 * or both copied from the same source value in b0). */
                if (!is_diamond && tv != fv) {
                    IRValue oth = arm_is_true ? tv : fv;
                    IRValue src_pv = pv, src_oth = oth;
                    int seen_pv = 0, seen_oth = 0;
                    for (size_t bi2 = b0->end - 1; bi2 > b0->start; bi2--) {
                        const IRInst *prev = &fn->insts.data[bi2 - 1];
                        if (!seen_pv && prev->dst == src_pv) {
                            if (prev->op == IR_COPY && prev->a >= 0)
                                src_pv = prev->a;
                            else
                                seen_pv = 1;
                        }
                        if (!seen_oth && prev->dst == src_oth) {
                            if (prev->op == IR_COPY && prev->a >= 0)
                                src_oth = prev->a;
                            else
                                seen_oth = 1;
                        }
                        if (src_pv == src_oth) {
                            sel_skip[k] = 1;
                            break;
                        }
                        if (seen_pv && seen_oth) break;
                    }
                }
                if (sel_skip[k] || (tv == fv && tv == pv)) {
                    sel_skip[k] = 1;
                    continue;
                }
                if (tv == fv) {
                    sel_v[k] = tv;
                    continue;
                }
                sel_v[k] = fn->next_value_id++;
                opt_set_value_meta(fn, sel_v[k], pw, pu, 0);
                IRInst sel = opt_make_inst(IR_SELECT, sel_v[k], tv, fv, 0,
                                           pw, pu, 0, cbr_loc);
                sel.c = cond_v;
                opt_push_inst(&out, sel);
            }
            for (int k = 0; k < nphit; k++) {
                if (sel_skip[k]) continue;
                IRValue pv = pdt[k];
                int pw = opt_val_width(fn, pv);
                int pu = opt_val_unsigned(fn, pv);
                opt_push_inst(&out, opt_make_inst(IR_COPY, pv, sel_v[k], -1, 0,
                                                  pw, pu, 0, cbr_loc));
            }
            opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, join_lbl,
                                              0, 0, 0, cbr_loc));

            if (fn->insts.len > b0->end)
                opt_push_range(&out, fn->insts.data + b0->end, fn->insts.len - b0->end);

            free(fn->insts.data);
            fn->insts = out;
            did_one = 1;
            total_changed = 1;
        }

        free(is_ovf_val);
        free(inst_blk);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        domtree_free(&dt);
        cfg_free(&cfg);

        if (!did_one) break;
        scalar_cfg_simplify(fn);
    }

    return total_changed;
}



/* Peel a short unique-def COPY chain (at most `max_hops`). */
static IRValue opt_sca_peel_copy(const IRFunction *fn, const int *udef,
                                 const int *def_cnt, IRValue v, int max_hops) {
    int nv = fn->next_value_id;
    for (int h = 0; h < max_hops && v >= 0 && v < nv
         && udef[v] >= 0 && def_cnt[v] == 1; h++) {
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op != IR_COPY || d->a < 0 || d->a >= nv) break;
        v = d->a;
    }
    return v;
}

/* Prove cond is exactly 0 or 1 (setcc, &1, const, or bool CAS). */
static int opt_value_is_bool01(const IRFunction *fn, const int *udef,
                               const int *def_cnt, IRValue cond) {
    int nv = fn->next_value_id;
    if (cond < 0 || cond >= nv) return 0;
    int cdef = udef[cond];
    for (int hop = 0; hop < 6 && cdef >= 0 && def_cnt[cond] == 1; hop++) {
        const IRInst *cd0 = &fn->insts.data[cdef];
        int pop = (int)cd0->op;
        if ((pop == IR_COPY || pop == IR_TRUNC || pop == IR_ZEXT || pop == IR_SEXT)
            && cd0->a >= 0 && cd0->a < nv) {
            cond = cd0->a;
            cdef = udef[cond];
            continue;
        }
        break;
    }
    if (cdef < 0 || def_cnt[cond] != 1) return 0;
    const IRInst *cd = &fn->insts.data[cdef];
    int cop = (int)cd->op;
    if (cop == IR_EQ || cop == IR_NE || cop == IR_LT || cop == IR_LE
        || cop == IR_GT || cop == IR_GE) {
        return !cd->is_float;
    }
    if (cop == IR_BAND && !cd->is_float) {
        int64_t imm = 0;
        int has_imm = 0;
        if (cd->a >= 0 && cd->a < nv && udef[cd->a] >= 0
            && fn->insts.data[udef[cd->a]].op == IR_CONST) {
            imm = fn->insts.data[udef[cd->a]].imm;
            has_imm = 1;
        } else if (cd->b >= 0 && cd->b < nv && udef[cd->b] >= 0
                   && fn->insts.data[udef[cd->b]].op == IR_CONST) {
            imm = fn->insts.data[udef[cd->b]].imm;
            has_imm = 1;
        }
        return has_imm && imm == 1;
    }
    if (cop == IR_CONST && (cd->imm == 0 || cd->imm == 1))
        return 1;
    /* Bool CAS lowers to sete / cset — result is exactly 0/1. */
    if (cop == IR_CALL && cd->call_name
        && strcmp(cd->call_name, "__fakecc_cas_bool") == 0)
        return 1;
    return 0;
}

/* Match unique-def BXOR(x, 1) / BXOR(1, x). */
static int opt_match_bxor1(const IRFunction *fn, const int *udef,
                           const int *def_cnt, const char *is_const,
                           const int64_t *cval, IRValue v, IRValue *base_out) {
    int nv = fn->next_value_id;
    if (v < 0 || v >= nv || udef[v] < 0 || def_cnt[v] != 1) return 0;
    const IRInst *x = &fn->insts.data[udef[v]];
    if (x->op != IR_BXOR || x->is_float) return 0;
    if (x->a < 0 || x->a >= nv || x->b < 0 || x->b >= nv) return 0;
    if (is_const[x->b] && cval[x->b] == 1 && !is_const[x->a]) {
        *base_out = x->a;
        return 1;
    }
    if (is_const[x->a] && cval[x->a] == 1 && !is_const[x->b]) {
        *base_out = x->b;
        return 1;
    }
    return 0;
}

/* SELECT(c, x^1, x) → x^c ; SELECT(c, x, x^1) → x^(c^1).
 * Requires a proven 0/1 condition.  Generalizes the sync bool-CAS cmov. */
static int opt_select_xor1(IRFunction *fn) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len == 0) return 0;
    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *sel = &fn->insts.data[i];
        if (sel->op != IR_SELECT || sel->is_float) continue;
        if (sel->width != 4 && sel->width != 8) continue;
        if (sel->a < 0 || sel->b < 0 || sel->c < 0) continue;
        if (sel->a >= nv || sel->b >= nv || sel->c >= nv) continue;
        if (!opt_value_is_bool01(fn, udef, def_cnt, sel->c)) continue;

        IRValue t = sel->a, f = sel->b;
        IRValue tbase = -1, fbase = -1;
        int t_xor1 = opt_match_bxor1(fn, udef, def_cnt, is_const, cval, t, &tbase);
        int f_xor1 = opt_match_bxor1(fn, udef, def_cnt, is_const, cval, f, &fbase);

        IRValue x = -1;
        int invert = 0;
        if (t_xor1 && !f_xor1) {
            IRValue froot = opt_sca_peel_copy(fn, udef, def_cnt, f, 4);
            IRValue tb = opt_sca_peel_copy(fn, udef, def_cnt, tbase, 4);
            if (froot != tb && f != tbase && froot != tbase) continue;
            x = tbase;
            invert = 0;
        } else if (f_xor1 && !t_xor1) {
            IRValue troot = opt_sca_peel_copy(fn, udef, def_cnt, t, 4);
            IRValue fb = opt_sca_peel_copy(fn, udef, def_cnt, fbase, 4);
            if (troot != fb && t != fbase && troot != fbase) continue;
            x = fbase;
            invert = 1;
        } else {
            continue;
        }

        /* Cond may be narrower than SELECT; BXOR at SELECT width is fine
         * when cond is 0/1 (zero-extends in the low bits). */
        IRValue cond = sel->c;
        SourceLoc loc = sel->loc;
        int uns = sel->is_unsigned;
        int w = sel->width;

        if (!invert) {
            sel->op = IR_BXOR;
            sel->a = x;
            sel->b = cond;
            sel->c = -1;
            sel->d = -1;
            sel->imm = 0;
            changed = 1;
            break;
        }

        /* inverted: x ^ (c ^ 1) */
        IRValue one = fn->next_value_id++;
        IRValue ncond = fn->next_value_id++;
        opt_set_value_meta(fn, one, w, uns, 0);
        opt_set_value_meta(fn, ncond, w, uns, 0);
        IRInstArray out;
        out.cap = fn->insts.len + 4;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));
        for (size_t j = 0; j < fn->insts.len; j++) {
            if (j == i) {
                opt_push_inst(&out, opt_make_inst(IR_CONST, one, -1, -1, 1,
                                                  w, uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_BXOR, ncond, cond, one, 0,
                                                  w, uns, 0, loc));
                opt_push_inst(&out, opt_make_inst(IR_BXOR, sel->dst, x, ncond, 0,
                                                  w, uns, 0, loc));
            } else {
                opt_push_inst(&out, fn->insts.data[j]);
            }
        }
        free(fn->insts.data);
        fn->insts = out;
        changed = 1;
        break;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* opt_select_cond_add — SELECT(ADD(base, addend), base, c) with c in {0,1}
 * becomes ADD(base, BAND(addend, NEG(c))) (gcc-style negl/and).  Accepts a
 * single COPY wrapper on the false arm or on either ADD operand so the
 * if-convert shape SELECT(ADD(v,a), COPY(v), c) matches. */
static int opt_select_cond_add(IRFunction *fn) {
    if (!g_opt_o2_mode || !fn || fn->next_value_id <= 0 || fn->insts.len == 0)
        return 0;
    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    memset(def_cnt, 0, (size_t)nv * sizeof(int));
    memset(udef, -1, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRValue d = fn->insts.data[i].dst;
        if (d < 0 || d >= nv) continue;
        def_cnt[d]++;
        if (udef[d] < 0) udef[d] = (int)i;
    }

    int changed = 0;
    IRInstArray out;
    out.data = xmalloc((fn->insts.len * 2 + 8) * sizeof(IRInst));
    out.len = 0;
    out.cap = fn->insts.len * 2 + 8;

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst in = fn->insts.data[i];
        if (in.op != IR_SELECT || in.is_float || (in.width != 4 && in.width != 8)
            || in.a < 0 || in.a >= nv || in.b < 0 || in.b >= nv
            || in.c < 0 || in.c >= nv) {
            opt_push_inst(&out, in);
            continue;
        }
        /* SELECT truth is nonzero/zero.  NEG(c) is only a valid all-ones
         * mask when c is exactly 0 or 1.  Prove that before rewriting. */
        {
            IRValue cond = in.c;
            int cdef = udef[cond];
            int cond_is_01 = 0;
            /* Peel COPY / TRUNC / ZEXT / SEXT so bit-and-1 and setcc results
             * that were width-adjusted still count as 0/1. */
            for (int hop = 0; hop < 6 && cdef >= 0 && def_cnt[cond] == 1; hop++) {
                const IRInst *cd0 = &fn->insts.data[cdef];
                int pop = (int)cd0->op;
                if ((pop == IR_COPY || pop == IR_TRUNC || pop == IR_ZEXT
                     || pop == IR_SEXT)
                    && cd0->a >= 0 && cd0->a < nv) {
                    cond = cd0->a;
                    cdef = udef[cond];
                    continue;
                }
                break;
            }
            if (cdef >= 0 && def_cnt[cond] == 1) {
                const IRInst *cd = &fn->insts.data[cdef];
                int cop = (int)cd->op;
                /* After peel, compare/BAND width may be narrower than SELECT;
                 * 0/1 still zero-extends safely into the NEG mask width. */
                if (cop == IR_EQ || cop == IR_NE || cop == IR_LT || cop == IR_LE
                    || cop == IR_GT || cop == IR_GE) {
                    if (!cd->is_float)
                        cond_is_01 = 1;
                } else if (cop == IR_BAND && !cd->is_float) {
                    int64_t imm = 0;
                    int has_imm = 0;
                    if (cd->a >= 0 && cd->a < nv && udef[cd->a] >= 0
                        && fn->insts.data[udef[cd->a]].op == IR_CONST) {
                        imm = fn->insts.data[udef[cd->a]].imm;
                        has_imm = 1;
                    } else if (cd->b >= 0 && cd->b < nv && udef[cd->b] >= 0
                               && fn->insts.data[udef[cd->b]].op == IR_CONST) {
                        imm = fn->insts.data[udef[cd->b]].imm;
                        has_imm = 1;
                    }
                    if (has_imm && imm == 1)
                        cond_is_01 = 1;
                } else if (cop == IR_CONST && (cd->imm == 0 || cd->imm == 1)) {
                    cond_is_01 = 1;
                }
            }
            if (!cond_is_01) {
                opt_push_inst(&out, in);
                continue;
            }
            in.c = cond;
        }
        if (def_cnt[in.a] != 1 || udef[in.a] < 0) {
            opt_push_inst(&out, in);
            continue;
        }
        const IRInst *add = &fn->insts.data[udef[in.a]];
        if (add->op != IR_ADD || add->is_float || add->width != in.width
            || add->a < 0 || add->a >= nv || add->b < 0 || add->b >= nv) {
            opt_push_inst(&out, in);
            continue;
        }

        IRValue base = -1, addend = -1;
        /* Reaching def of false arm: walk back to the latest def of in.b
         * before this SELECT (handles multi-def phi-slot COPYs). */
        int fdef = -1;
        for (size_t j = i; j > 0; j--) {
            if (fn->insts.data[j - 1].dst == in.b) { fdef = (int)(j - 1); break; }
        }
        IRValue fsrc = in.b;
        if (fdef >= 0 && fn->insts.data[fdef].op == IR_COPY
            && fn->insts.data[fdef].a >= 0)
            fsrc = fn->insts.data[fdef].a;
        /* Phi-web: false arm and ADD base may be distinct SSA ids that
         * COPY-reach the same root (if-convert leaves both live). */
        IRValue froot = opt_sca_peel_copy(fn, udef, def_cnt, fsrc, 4);
        IRValue aroot = opt_sca_peel_copy(fn, udef, def_cnt, add->a, 4);
        IRValue broot = opt_sca_peel_copy(fn, udef, def_cnt, add->b, 4);

        if (add->a == in.b || add->a == fsrc || aroot == froot || aroot == in.b) {
            base = add->a;
            addend = add->b;
        } else if (add->b == in.b || add->b == fsrc || broot == froot
                   || broot == in.b) {
            base = add->b;
            addend = add->a;
        }

        if (base < 0) {
            opt_push_inst(&out, in);
            continue;
        }

        /* Only rewrite when the ADD feeding the SELECT is sole-use (the
         * SELECT), so we do not leave a dead-but-live ADD with side uses. */
        int add_uses = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *u = &fn->insts.data[j];
            if (u->a == in.a) add_uses++;
            if (u->b == in.a) add_uses++;
            if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == in.a)
                add_uses++;
            if (u->op == IR_CALL) {
                for (int k = 0; k < u->call_nargs; k++)
                    if (u->call_args[k] == in.a) add_uses++;
            }
        }
        if (add_uses != 1) {
            opt_push_inst(&out, in);
            continue;
        }

        int w = in.width;
        int uns = in.is_unsigned;
        IRValue vneg = fn->next_value_id++;
        IRValue vmask = fn->next_value_id++;
        IRValue vadd = fn->next_value_id++;
        opt_set_value_meta(fn, vneg, w, uns, 0);
        opt_set_value_meta(fn, vmask, w, uns, 0);
        opt_set_value_meta(fn, vadd, w, uns, 0);
        /* Grow udef/def_cnt not needed — we only emit into out. */
        opt_push_inst(&out, opt_make_inst(IR_NEG, vneg, in.c, -1, 0, w, uns, 0, in.loc));
        opt_push_inst(&out, opt_make_inst(IR_BAND, vmask, addend, vneg, 0, w, uns, 0, in.loc));
        opt_push_inst(&out, opt_make_inst(IR_ADD, vadd, base, vmask, 0, w, uns, 0, in.loc));
        /* Keep SELECT's dst via COPY so later uses of the old SELECT id work. */
        opt_push_inst(&out, opt_make_inst(IR_COPY, in.dst, vadd, -1, 0, w, uns, 0, in.loc));
        changed = 1;
    }
    free(def_cnt);
    free(udef);
    if (!changed) {
        free(out.data);
        return 0;
    }
    free(fn->insts.data);
    fn->insts = out;
    return 1;
}

/* Hoist additive constants out of integer ADD chains:
 *   ADD(x, ADD(y, c)) -> ADD(ADD(x, y), c)
 *   ADD(ADD(x, c), y) -> ADD(ADD(x, y), c)
 * when the inner ADD(y, c) is single-use and y is not redefined in between.
 * Lets scalar_peephole fold all constants in `x + (i+1) + (i+2) + ...` into
 * one constant add and eliminates live-range pressure from eager `i+k` temps. */
static int opt_reassoc_add(IRFunction *fn) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len == 0) return 0;
    int n_add = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ADD && !in->is_float && (in->width == 4 || in->width == 8))
            if (++n_add >= 2) break;
    }
    if (n_add < 2) return 0;
    int total = 0;

    for (int pass = 0; pass < 12; pass++) {
        int nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        int *use_cnt = xmalloc((size_t)nv * sizeof(int));
        memset(use_cnt, 0, (size_t)nv * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                continue;
            if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < nv)
                use_cnt[in->b]++;
            if ((in->op == IR_RETURN || in->op == IR_SELECT)
                && in->c >= 0 && in->c < nv)
                use_cnt[in->c]++;
            if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
                use_cnt[in->d]++;
            if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv)
                use_cnt[in->dst]++;
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                    use_cnt[in->call_callee]++;
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue av = in->call_args[k];
                    if (av >= 0 && av < nv) use_cnt[av]++;
                }
            }
        }

        /* Assign block IDs in O(N) without building full CFG pred/succ lists. */
        int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
        int cur_blk = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            IROpcode op = fn->insts.data[i].op;
            if (op == IR_LABEL && i > 0) cur_blk++;
            inst_blk[i] = cur_blk;
            if (op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
                || op == IR_JMP_PTR || op == IR_RETURN)
                cur_blk++;
        }

        /* Quick check before allocating out.data (~128B * insts.len). */
        int any_cand = 0;
        for (size_t i = 0; i < fn->insts.len && !any_cand; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_ADD && !in->is_float && (in->width == 4 || in->width == 8)
                && in->dst >= 0 && in->dst < nv && in->a >= 0 && in->a < nv
                && in->b >= 0 && in->b < nv && !is_const[in->a] && !is_const[in->b]) {
                if ((udef[in->a] >= 0 && fn->insts.data[udef[in->a]].op == IR_ADD)
                    || (udef[in->b] >= 0 && fn->insts.data[udef[in->b]].op == IR_ADD))
                    any_cand = 1;
            }
        }
        if (!any_cand) {
            free(inst_blk);
            free(use_cnt);
            free(def_cnt);
            free(udef);
            free(is_const);
            free(cval);
            break;
        }

        IRInstArray out;
        out.cap = 0;
        out.len = 0;
        out.data = NULL;
        int changed = 0;

        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *inp = &fn->insts.data[i];
            if (inp->op == IR_ADD && !inp->is_float && (inp->width == 4 || inp->width == 8)
                && inp->dst >= 0 && inp->dst < nv && inp->a >= 0 && inp->a < nv
                && inp->b >= 0 && inp->b < nv && !is_const[inp->a] && !is_const[inp->b]) {
                IRInst in = *inp;
                IRValue other = -1, inner_y = -1, inner_c = -1;
                int matched = 0;
                for (int side = 0; side < 2 && !matched; side++) {
                    IRValue cand = side ? in.a : in.b;
                    IRValue oth = side ? in.b : in.a;
                    if (use_cnt[cand] < 1 || use_cnt[cand] > 2 || udef[cand] < 0) continue;
                    size_t cdi = (size_t)udef[cand];
                    if (cdi >= i || inst_blk[cdi] != inst_blk[i]) continue;
                    const IRInst *cd = &fn->insts.data[cdi];
                    if (cd->op != IR_ADD || cd->is_float || cd->width != in.width)
                        continue;
                    IRValue y = -1, c = -1;
                    if (cd->b >= 0 && cd->b < nv && is_const[cd->b]
                        && cd->a >= 0 && cd->a < nv && !is_const[cd->a]) {
                        y = cd->a; c = cd->b;
                    } else if (cd->a >= 0 && cd->a < nv && is_const[cd->a]
                               && cd->b >= 0 && cd->b < nv && !is_const[cd->b]) {
                        y = cd->b; c = cd->a;
                    } else {
                        continue;
                    }
                    /* Do not break pointer base + disp GEPs (width 8 with addr base). */
                    if (in.width == 8 && udef[y] >= 0) {
                        IROpcode yop = fn->insts.data[udef[y]].op;
                        if (yop == IR_ADDR || yop == IR_GADDR || yop == IR_GADDR_TLS)
                            continue;
                    }
                    /* Verify y is not redefined between cdi and i. */
                    int redef = 0;
                    if (def_cnt[y] > 1) {
                        for (size_t k = cdi + 1; k < i; k++) {
                            if (fn->insts.data[k].dst == y) { redef = 1; break; }
                        }
                    }
                    if (redef) continue;
                    /* Keep `x + (y + C)` intact when `(y + C)` is shared
                     * (use_cnt >= 2).  Pulling C out to `(x + y) + C`
                     * duplicates work and hides a derived IV candidate
                     * such as `i*3+1` (gcc -O1 sroa).  Sole-use
                     * `acc + (i + C)` may still reassoc for lea C(%acc,%i). */
                    if (use_cnt[cand] >= 2) continue;
                    other = oth;
                    inner_y = y;
                    inner_c = c;
                    matched = 1;
                }
                if (matched) {
                    if (!changed) {
                        out.cap = fn->insts.len + 32;
                        out.data = xmalloc(out.cap * sizeof(IRInst));
                        opt_push_range(&out, fn->insts.data, i);
                    }
                    IRValue t = fn->next_value_id++;
                    opt_set_value_meta(fn, t, in.width, in.is_unsigned, 0);
                    opt_push_inst(&out, opt_make_inst(IR_ADD, t, other, inner_y, 0,
                                                      in.width, in.is_unsigned, 0, in.loc));
                    in.a = t;
                    in.b = inner_c;
                    opt_push_inst(&out, in);
                    changed = 1;
                    continue;
                }
                /* Collapse repeated identical addends in ADD chains:
                 *   ADD(ADD(x, y), y)            -> ADD(x, MUL(y, 2))
                 *   ADD(ADD(x, MUL/SHL(y, k)), y)-> ADD(x, MUL(y, k + 1)) */
                int rep_matched = 0;
                IRValue rep_x = -1, rep_y = -1;
                int64_t rep_k = 0;
                for (int side = 0; side < 2 && !rep_matched; side++) {
                    IRValue lhs = side ? in.b : in.a;
                    IRValue y = side ? in.a : in.b;
                    if (use_cnt[lhs] != 1 || udef[lhs] < 0) continue;
                    size_t ldi = (size_t)udef[lhs];
                    if (ldi >= i || inst_blk[ldi] != inst_blk[i]) continue;
                    const IRInst *ld = &fn->insts.data[ldi];
                    if (ld->op != IR_ADD || ld->is_float || ld->width != in.width)
                        continue;
                    if (ld->a < 0 || ld->a >= nv || ld->b < 0 || ld->b >= nv)
                        continue;
                    for (int ls = 0; ls < 2 && !rep_matched; ls++) {
                        IRValue term = ls ? ld->a : ld->b;
                        IRValue x = ls ? ld->b : ld->a;
                        if (is_const[x]) continue;
                        int64_t mult = 0;
                        if (term == y) {
                            mult = 2;
                        } else if (use_cnt[term] == 1 && udef[term] >= 0
                                   && (size_t)udef[term] < ldi
                                   && inst_blk[udef[term]] == inst_blk[i]) {
                            const IRInst *td = &fn->insts.data[udef[term]];
                            if (td->op == IR_MUL && !td->is_float && td->width == in.width) {
                                if (td->a == y && td->b >= 0 && td->b < nv
                                    && is_const[td->b] && cval[td->b] >= 2 && cval[td->b] <= 64)
                                    mult = cval[td->b] + 1;
                                else if (td->b == y && td->a >= 0 && td->a < nv
                                         && is_const[td->a] && cval[td->a] >= 2 && cval[td->a] <= 64)
                                    mult = cval[td->a] + 1;
                            } else if (td->op == IR_SHL && !td->is_float && td->width == in.width
                                       && td->a == y && td->b >= 0 && td->b < nv
                                       && is_const[td->b] && cval[td->b] >= 1 && cval[td->b] <= 5) {
                                mult = (1LL << cval[td->b]) + 1;
                            }
                        }
                        if (mult < 2) continue;
                        int redef = 0;
                        if (def_cnt[x] > 1 || def_cnt[y] > 1) {
                            for (size_t k = ldi + 1; k < i; k++) {
                                IRValue kd = fn->insts.data[k].dst;
                                if (kd == x || kd == y) { redef = 1; break; }
                            }
                        }
                        if (redef) continue;
                        rep_x = x;
                        rep_y = y;
                        rep_k = mult;
                        rep_matched = 1;
                    }
                }
                if (rep_matched) {
                    if (!changed) {
                        out.cap = fn->insts.len + 32;
                        out.data = xmalloc(out.cap * sizeof(IRInst));
                        opt_push_range(&out, fn->insts.data, i);
                    }
                    IRValue ck = fn->next_value_id++;
                    IRValue mulv = fn->next_value_id++;
                    opt_set_value_meta(fn, ck, in.width, in.is_unsigned, 0);
                    opt_set_value_meta(fn, mulv, in.width, in.is_unsigned, 0);
                    opt_push_inst(&out, opt_make_inst(IR_CONST, ck, -1, -1, rep_k,
                                                      in.width, in.is_unsigned, 0, in.loc));
                    opt_push_inst(&out, opt_make_inst(IR_MUL, mulv, rep_y, ck, 0,
                                                      in.width, in.is_unsigned, 0, in.loc));
                    in.a = rep_x;
                    in.b = mulv;
                    opt_push_inst(&out, in);
                    changed = 1;
                    continue;
                }
            }
            if (changed)
                opt_push_inst_p(&out, inp);
        }

        if (changed) {
            free(fn->insts.data);
            fn->insts = out;
        }
        free(inst_blk);
        free(use_cnt);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);

        if (!changed) break;
        total = 1;
        scalar_opt_o1(fn);
    }

    return total;
}

/* Correlated-branch jump threading: when a block B_cbr only tests a single-def
 * condition `CBR(cond_v, L_t, L_f)` that was already branched on earlier,
 * thread predecessors where `cond_v` is known true/false straight to L_t/L_f.
 * Also splits a tiny (<= 10 inst) 2-predecessor merge block B_mid feeding
 * B_cbr when its two incoming edges carry opposite known values of cond_v. */
static int opt_jt_edge_known(const IRFunction *fn, const CFG *cfg,
                             const int *known, int pred, int succ,
                             IRValue cond_v) {
    const CFGBlock *pb = &cfg->blocks[pred];
    if (pb->end > pb->start) {
        const IRInst *last = &fn->insts.data[pb->end - 1];
        if (last->op == IR_CBR && last->a == cond_v && last->imm != last->b) {
            int slbl = cfg->blocks[succ].label;
            if (slbl >= 0) {
                if (last->imm == slbl) return 1;
                if (last->b == slbl) return -1;
            }
            return 0;
        }
    }
    return known[pred];
}

static int opt_jump_thread(IRFunction *fn) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len == 0
        || fn_has_nonlocal_cf(fn))
        return 0;
    int total_changed = 0;

    for (int iter = 0; iter < 8; iter++) {
        int nv = fn->next_value_id;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 4) { cfg_free(&cfg); break; }

        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        opt_build_def_counts(fn, def_cnt, NULL, NULL, NULL);

        int *cbr_uses = xmalloc((size_t)nv * sizeof(int));
        memset(cbr_uses, 0, (size_t)nv * sizeof(int));
        for (size_t ci = 0; ci < nb; ci++) {
            const CFGBlock *cb = &cfg.blocks[ci];
            if (cb->end <= cb->start) continue;
            const IRInst *cbr = &fn->insts.data[cb->end - 1];
            if (cbr->op == IR_CBR && cbr->a >= 0 && cbr->a < nv)
                cbr_uses[cbr->a]++;
        }

        int *known = xmalloc(nb * sizeof(int));
        int did_one = 0;

        for (size_t ci = 0; ci < nb && !did_one; ci++) {
            const CFGBlock *cb = &cfg.blocks[ci];
            if (cb->end <= cb->start) continue;
            const IRInst *cbr = &fn->insts.data[cb->end - 1];
            if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
            if (def_cnt[cbr->a] != 1 || cbr_uses[cbr->a] < 2) continue;
            int lt = (int)cbr->imm, lf = cbr->b;
            if (lt < 0 || lf < 0 || lt == lf || lt == cb->label || lf == cb->label)
                continue;
            IRValue cond_v = cbr->a;

            /* Propagate known sign of cond_v (+1 true, -1 false, 0 unknown). */
            memset(known, 0, nb * sizeof(int));
            for (int r = 0; r < 8; r++) {
                int ch = 0;
                for (size_t b = 0; b < nb; b++) {
                    if ((int)b == cfg.entry || cfg.blocks[b].num_preds == 0) continue;
                    int all_k = 0;
                    int ok = 1;
                    for (size_t pi = 0; pi < cfg.blocks[b].num_preds; pi++) {
                        int p = cfg.blocks[b].preds[pi];
                        int ek = opt_jt_edge_known(fn, &cfg, known, p, (int)b, cond_v);
                        if (ek == 0) { ok = 0; break; }
                        if (all_k == 0) all_k = ek;
                        else if (all_k != ek) { ok = 0; break; }
                    }
                    if (ok && all_k != 0 && known[b] != all_k) {
                        known[b] = all_k;
                        ch = 1;
                    }
                }
                if (!ch) break;
            }

            /* Direct fold: if cond_v is already known on EVERY path into ci,
             * replace ci's CBR directly with BR(lt or lf). */
            if (known[ci] != 0) {
                IRInst *mc = &fn->insts.data[cb->end - 1];
                mc->op = IR_BR;
                mc->a = -1;
                mc->b = -1;
                mc->imm = (known[ci] > 0) ? lt : lf;
                did_one = 1;
                total_changed = 1;
                break;
            }

            /* Remaining cases require a bare `LABEL; CBR` block.
             * IR_DBG_VALUE markers sit between them under -g; counting
             * them would skip threading and make -g change .text. */
            if (cb->label < 0 || cb->end <= cb->start
                || fn->insts.data[cb->start].op != IR_LABEL)
                continue;
            {
                size_t bi = cb->start + 1;
                while (bi < cb->end && fn->insts.data[bi].op == IR_DBG_VALUE)
                    bi++;
                if (bi + 1 != cb->end || fn->insts.data[bi].op != IR_CBR)
                    continue;
            }

            /* Try Case A (direct thread) then Case B (2-pred split clone) on preds of ci. */
            for (size_t pi = 0; pi < cb->num_preds && !did_one; pi++) {
                int mb = cb->preds[pi];
                if (mb < 0 || (size_t)mb >= nb || mb == (int)ci) continue;
                const CFGBlock *mblk = &cfg.blocks[mb];
                if (mblk->num_succs != 1 || mblk->succs[0] != (int)ci) continue;
                if (mblk->end <= mblk->start) continue;
                int ends_br = (fn->insts.data[mblk->end - 1].op == IR_BR);

                if (known[mb] != 0) {
                    int tgt = (known[mb] > 0) ? lt : lf;
                    if (ends_br) {
                        fn->insts.data[mblk->end - 1].imm = tgt;
                    } else {
                        IRInstArray out;
                        out.cap = fn->insts.len + 2;
                        out.len = 0;
                        out.data = xmalloc(out.cap * sizeof(IRInst));
                        opt_push_range(&out, fn->insts.data, mblk->end);
                        opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, tgt,
                                                          0, 0, 0, cbr->loc));
                        if (fn->insts.len > mblk->end)
                            opt_push_range(&out, fn->insts.data + mblk->end,
                                           fn->insts.len - mblk->end);
                        free(fn->insts.data);
                        fn->insts = out;
                    }
                    did_one = 1;
                    total_changed = 1;
                    break;
                }

                /* Case B: tiny 2-pred merge block whose 2 incoming edges know
                 * opposite truth values of cond_v. */
                if (mblk->num_preds != 2 || mblk->label < 0 || mb == cfg.entry)
                    continue;
                int p0 = mblk->preds[0], p1 = mblk->preds[1];
                if (p0 == mb || p1 == mb || p0 == (int)ci || p1 == (int)ci)
                    continue;
                int k0 = opt_jt_edge_known(fn, &cfg, known, p0, mb, cond_v);
                int k1 = opt_jt_edge_known(fn, &cfg, known, p1, mb, cond_v);
                if (k0 == 0 || k1 == 0 || k0 == k1) continue;

                /* Ensure p0 ends in an explicit BR/CBR targeting mblk->label
                 * (swap p0/p1 if only p1 does). */
                const CFGBlock *pb0 = &cfg.blocks[p0];
                int p0_expl = (pb0->end > pb0->start
                               && (fn->insts.data[pb0->end - 1].op == IR_BR
                                   || fn->insts.data[pb0->end - 1].op == IR_CBR));
                if (!p0_expl) {
                    int tmp = p0; p0 = p1; p1 = tmp;
                    tmp = k0; k0 = k1; k1 = tmp;
                    pb0 = &cfg.blocks[p0];
                    p0_expl = (pb0->end > pb0->start
                               && (fn->insts.data[pb0->end - 1].op == IR_BR
                                   || fn->insts.data[pb0->end - 1].op == IR_CBR));
                    if (!p0_expl) continue;
                }

                size_t m_start = mblk->start;
                if (m_start < mblk->end && fn->insts.data[m_start].op == IR_LABEL)
                    m_start++;
                size_t m_end = ends_br ? (mblk->end - 1) : mblk->end;
                size_t nreal = 0;
                for (size_t ii = m_start; ii < m_end; ii++)
                    if (fn->insts.data[ii].op != IR_DBG_VALUE) nreal++;
                if (nreal > 18) continue;

                /* Verify every inst in mblk is clonable and no single-def temp
                 * escapes outside mblk. */
                int clonable = 1;
                char *m_def = xmalloc((size_t)nv);
                memset(m_def, 0, (size_t)nv);
                for (size_t ii = m_start; ii < m_end; ii++) {
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->op == IR_CALL || in->op == IR_ASM || in->op == IR_ALLOCA
                        || in->op == IR_DYN_ALLOCA || in->op == IR_LABEL
                        || in->op == IR_BR || in->op == IR_CBR
                        || in->op == IR_BR_TABLE || in->op == IR_JMP_PTR
                        || in->op == IR_RETURN || in->op == IR_LADDR
                        || in->op == IR_LONGJMP
                        || opt_op_vec_store(in->op) || in->is_volatile) {
                        clonable = 0; break;
                    }
                    if (in->op == IR_DBG_VALUE) continue;
                    if (in->dst >= 0 && in->dst < nv) {
                        if (in->dst == cond_v) { clonable = 0; break; }
                        if (def_cnt[in->dst] == 1) m_def[in->dst] = 1;
                    }
                    if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv)
                        clonable = 0;
                }
                for (size_t ii = 0; ii < fn->insts.len && clonable; ii++) {
                    if (ii >= mblk->start && ii < mblk->end) continue;
                    const IRInst *u = &fn->insts.data[ii];
                    if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                        continue;
                    if (u->op != IR_ADDR && u->a >= 0 && u->a < nv && m_def[u->a])
                        clonable = 0;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b >= 0 && u->b < nv && m_def[u->b])
                        clonable = 0;
                    if ((u->op == IR_RETURN || u->op == IR_SELECT)
                        && u->c >= 0 && u->c < nv && m_def[u->c])
                        clonable = 0;
                    if (u->op == IR_RETURN && u->d >= 0 && u->d < nv && m_def[u->d])
                        clonable = 0;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        if (u->op == IR_CALL && u->call_callee >= 0
                            && u->call_callee < nv && m_def[u->call_callee])
                            clonable = 0;
                        for (int k = 0; k < u->call_nargs; k++) {
                            IRValue av = u->call_args[k];
                            if (av >= 0 && av < nv && m_def[av]) clonable = 0;
                        }
                    }
                }
                if (!clonable) { free(m_def); continue; }

                int clone_lbl = fn->next_label_id++;
                int tgt0 = (k0 > 0) ? lt : lf;
                int tgt1 = (k1 > 0) ? lt : lf;

                /* Redirect p0 -> clone_lbl. */
                IRInst *p0_term = &fn->insts.data[pb0->end - 1];
                if (p0_term->op == IR_BR && p0_term->imm == mblk->label) {
                    p0_term->imm = clone_lbl;
                } else if (p0_term->op == IR_CBR) {
                    if (p0_term->imm == mblk->label) p0_term->imm = clone_lbl;
                    else if (p0_term->b == mblk->label) p0_term->b = clone_lbl;
                }

                IRValue *vmap = xmalloc((size_t)nv * sizeof(IRValue));
                for (int v = 0; v < nv; v++) vmap[v] = v;
                for (size_t ii = m_start; ii < m_end; ii++) {
                    IRValue d = fn->insts.data[ii].dst;
                    if (d >= 0 && d < nv && m_def[d]) {
                        IRValue nd = fn->next_value_id++;
                        vmap[d] = nd;
                        opt_set_value_meta(fn, nd, opt_val_width(fn, d),
                                           opt_val_unsigned(fn, d),
                                           opt_val_float(fn, d));
                    }
                }

                IRInstArray out;
                out.cap = fn->insts.len + (m_end - m_start) + 8;
                out.len = 0;
                out.data = xmalloc(out.cap * sizeof(IRInst));

                if (ends_br && mblk->end > 0) {
                    opt_push_range(&out, fn->insts.data, mblk->end - 1);
                    IRInst br1 = fn->insts.data[mblk->end - 1];
                    br1.imm = tgt1;
                    opt_push_inst_p(&out, &br1);
                } else {
                    opt_push_range(&out, fn->insts.data, mblk->end);
                }
                if (!ends_br) {
                    opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, tgt1,
                                                      0, 0, 0, cbr->loc));
                }
                /* Insert cloned block right after mblk (unreachable by fallthrough). */
                opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, clone_lbl,
                                                  0, 0, 0, cbr->loc));
                for (size_t ii = m_start; ii < m_end; ii++) {
                    IRInst cl = fn->insts.data[ii];
                    if (cl.op == IR_DBG_VALUE) continue;
                    if (cl.op != IR_ADDR && cl.a >= 0 && cl.a < nv) cl.a = vmap[cl.a];
                    if (cl.op != IR_CBR && cl.b >= 0 && cl.b < nv) cl.b = vmap[cl.b];
                    if (cl.op == IR_SELECT && cl.c >= 0 && cl.c < nv) cl.c = vmap[cl.c];
                    if (cl.dst >= 0 && cl.dst < nv) cl.dst = vmap[cl.dst];
                    if (cl.call_name) cl.call_name = xstrdup(cl.call_name);
                    cl.call_args = NULL; cl.call_arg_on_stack = NULL;
                    cl.call_arg_nbytes = NULL; cl.asm_constraints = NULL;
                    cl.asm_clobbers = NULL;
                    opt_push_inst(&out, cl);
                }
                opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, tgt0,
                                                  0, 0, 0, cbr->loc));
                if (fn->insts.len > mblk->end)
                    opt_push_range(&out, fn->insts.data + mblk->end,
                                   fn->insts.len - mblk->end);

                free(fn->insts.data);
                fn->insts = out;
                free(vmap);
                free(m_def);
                did_one = 1;
                total_changed = 1;
                break;
            }
        }

        free(known);
        free(cbr_uses);
        free(def_cnt);
        cfg_free(&cfg);

        if (!did_one) break;
        scalar_opt_o1(fn);
    }

    return total_changed;
}

static int fn_has_potential_loop(const IRFunction *fn) {
    if (!fn || fn->insts.len == 0) return 0;
    int max_lbl = -1;
    int has_br_or_cbr = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL && in->imm > max_lbl) max_lbl = (int)in->imm;
        else if (in->op == IR_BR || in->op == IR_CBR) has_br_or_cbr = 1;
        else if (in->op == IR_BR_TABLE || in->op == IR_JMP_PTR) return 1;
    }
    if (!has_br_or_cbr || max_lbl < 0) return 0;
    if (max_lbl > 100000) return 1;
    char *seen = xmalloc((size_t)(max_lbl + 1));
    memset(seen, 0, (size_t)(max_lbl + 1));
    int back = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL && in->imm >= 0 && in->imm <= max_lbl) {
            seen[in->imm] = 1;
        } else if (in->op == IR_BR) {
            if (in->imm >= 0 && in->imm <= max_lbl && seen[in->imm]) { back = 1; break; }
        } else if (in->op == IR_CBR) {
            if ((in->imm >= 0 && in->imm <= max_lbl && seen[in->imm])
                || (in->b >= 0 && in->b <= max_lbl && seen[in->b])) { back = 1; break; }
        }
    }
    free(seen);
    return back;
}

static int fn_count_cbr(const IRFunction *fn) {
    int n = 0;
    for (size_t i = 0; i < fn->insts.len; i++)
        if (fn->insts.data[i].op == IR_CBR) n++;
    return n;
}

static int opt_ipa_fn_eligible(const IRFunction *fn) {
    if (!fn || !fn->name || !fn->is_static || fn->is_weak || fn->is_naked
        || fn->needs_apply || fn->needs_apply_args)
        return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ASM || in->op == IR_LONGJMP
            || in->op == IR_JMP_PTR)
            return 0;
        if (in->op == IR_CALL && in->call_name
            && strcmp(in->call_name, "va_start") != 0
            && strcmp(in->call_name, "va_arg") != 0
            && strcmp(in->call_name, "va_end") != 0)
            return 0;
        if (in->op == IR_CALL && !in->call_name)
            return 0;
    }
    return 1;
}

static void opt_fn_ipa_clobbers(const IRFunction *fn,
                                uint32_t *gp_mask, uint32_t *xmm_mask) {
    const uint32_t caller_gp =
        (1u << REG_RAX) | (1u << REG_RCX) | (1u << REG_RDX)
        | (1u << REG_RSI) | (1u << REG_RDI) | (1u << REG_R8)
        | (1u << REG_R9) | (1u << REG_R10) | (1u << REG_R11);
    const uint32_t caller_xmm = (1u << REG_XMM_ALLOCATABLE) - 1u;
    *gp_mask = 0;
    *xmm_mask = 0;
    if (!opt_ipa_fn_eligible(fn)) {
        *gp_mask = caller_gp;
        *xmm_mask = caller_xmm;
        return;
    }
    const RAResult *gp_ra = (const RAResult *)fn->ra;
    const RAResult *xmm_ra = (const RAResult *)fn->ra_xmm;
    if (gp_ra) {
        for (int v = 0; v < gp_ra->num_values; v++) {
            int r = gp_ra->reg[v];
            if (r >= 0 && r < 32 && (caller_gp & (1u << r)))
                *gp_mask |= 1u << r;
        }
    }
    if (xmm_ra) {
        for (int v = 0; v < xmm_ra->num_values; v++) {
            int r = xmm_ra->reg[v];
            if (r >= 0 && r < 32 && (caller_xmm & (1u << r)))
                *xmm_mask |= 1u << r;
        }
    }
    if (fn_needs_r11_scratch(fn))
        *gp_mask |= 1u << REG_R11;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CALL && in->call_name
            && strcmp(in->call_name, "va_arg") == 0
            && (in->is_float || (in->float_imm & 0x10)))
            *xmm_mask |= 1u;
    }
}

/* ================================================================== */
/* O2: fully unroll a tiny constant-trip counted loop, including one  */
/* with an early exit (memcmp-style byte compares).  Partial unrolling */
/* skips these because the trip count is below 8 and the body is not  */
/* a single basic block.  Each iteration substitutes the induction     */
/* variable with a constant so later folding can turn literal byte     */
/* loads into immediate compares.                                      */
/* ================================================================== */

static int fu_bad_inst(const IRInst *in) {
    if (in->is_volatile || in->is_float) return 1;
    switch (in->op) {
    case IR_CALL: case IR_ASM: case IR_ALLOCA: case IR_DYN_ALLOCA:
    case IR_RETURN: case IR_BR_TABLE: case IR_JMP_PTR: case IR_LADDR:
    case IR_LONGJMP: case IR_PARAM: case IR_STACK_SAVE: case IR_STACK_RESTORE:
    case IR_FRAME_ADDR: case IR_RETURN_ADDR:
    case IR_ADDO: case IR_SUBO: case IR_MULO:
    case IR_FCMP: case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV:
        return 1;
    default:
        break;
    }
    if (opt_op_vec_store(in->op) || ir_op_with_overflow(in->op)) return 1;
    return 0;
}

static int fu_is_term(IROpcode op) {
    return op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
        || op == IR_JMP_PTR || op == IR_RETURN;
}

static int fu_used_outside(const IRFunction *fn, const CFG *cfg,
                           const DomTree *dt, const char *in_loop,
                           const int *inst_blk, IRValue v, int header) {
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        int uses = 0;
        if (in->op != IR_ADDR && in->a == v) uses = 1;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == v)
            uses = 1;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == v) uses = 1;
        if (in->op == IR_RETURN && in->d == v) uses = 1;
        if (in->op == IR_CALL && in->call_callee == v) uses = 1;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] == v) uses = 1;
        }
        if (!uses) continue;
        int b = inst_blk[i];
        if (b >= 0 && (size_t)b < cfg->num && in_loop[b]) continue;
        /* A use that dominates the header is the preheader init, not a
         * value carried out of the loop. */
        if (b >= 0 && domtree_dominates(dt, b, header)) continue;
        return 1;
    }
    return 0;
}

static void fu_apply_ops(IRInst *ci, const IRValue *vmap, int nv) {
    if (ci->a >= 0 && ci->a < nv && ci->op != IR_LABEL && ci->op != IR_BR)
        ci->a = vmap[ci->a];
    if (ci->b >= 0 && ci->b < nv && ci->op != IR_CBR && ci->op != IR_LABEL
        && ci->op != IR_BR && ci->op != IR_CALL && ci->op != IR_ASM)
        ci->b = vmap[ci->b];
    if (ci->c >= 0 && ci->c < nv && (ci->op == IR_RETURN || ci->op == IR_SELECT))
        ci->c = vmap[ci->c];
    if (ci->d >= 0 && ci->d < nv && ci->op == IR_RETURN)
        ci->d = vmap[ci->d];
    if ((ci->op == IR_CALL || ci->op == IR_ASM) && ci->call_args) {
        for (int k = 0; k < ci->call_nargs; k++) {
            IRValue a = ci->call_args[k];
            if (a >= 0 && a < nv) ci->call_args[k] = vmap[a];
        }
        if (ci->op == IR_CALL && ci->call_callee >= 0 && ci->call_callee < nv)
            ci->call_callee = vmap[ci->call_callee];
    }
}

static IRInst fu_dup(const IRInst *in) {
    IRInst c = *in;
    c.call_name = in->call_name ? xstrdup(in->call_name) : NULL;
    c.call_args = NULL;
    c.call_arg_on_stack = NULL;
    c.call_arg_nbytes = NULL;
    c.asm_constraints = NULL;
    c.asm_clobbers = NULL;
    if (in->call_nargs > 0 && in->call_args) {
        c.call_args = xmalloc((size_t)in->call_nargs * sizeof(IRValue));
        memcpy(c.call_args, in->call_args, (size_t)in->call_nargs * sizeof(IRValue));
        if (in->call_arg_on_stack) {
            c.call_arg_on_stack = xmalloc((size_t)in->call_nargs);
            memcpy(c.call_arg_on_stack, in->call_arg_on_stack, (size_t)in->call_nargs);
        }
        if (in->call_arg_nbytes) {
            c.call_arg_nbytes = xmalloc((size_t)in->call_nargs * sizeof(int));
            memcpy(c.call_arg_nbytes, in->call_arg_nbytes,
                   (size_t)in->call_nargs * sizeof(int));
        }
    }
    return c;
}

static int opt_loop_full_unroll(IRFunction *fn) {
    if (!g_opt_o2_mode || !fn || fn->next_value_id <= 0 || fn->insts.len == 0
        || fn_has_nonlocal_cf(fn))
        return 0;
    /* Main after inlining is large; still unroll, but don't chase loops
     * inside already-huge functions where a 4x clone blows the I-cache. */
    if (fn->insts.len > 40000) return 0;

    int total = 0;
    for (int pass = 0; pass < 32; pass++) {
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        size_t nb = cfg.num;
        if (nb < 2) { cfg_free(&cfg); break; }
        DomTree dt;
        domtree_build_idom(&dt, &cfg);

        int nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
        for (size_t b = 0; b < nb; b++)
            for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
                inst_blk[i] = (int)b;

        NatLoop *loops = NULL;
        int nloops = 0;
        int *hdr_to_loop = xmalloc(nb * sizeof(int));
        for (size_t i = 0; i < nb; i++) hdr_to_loop[i] = -1;
        int *stk = xmalloc(nb * sizeof(int));
        for (size_t bi = 0; bi < nb; bi++) {
            const CFGBlock *b = &cfg.blocks[bi];
            for (size_t si = 0; si < b->num_succs; si++) {
                int h = b->succs[si];
                if (h < 0 || (size_t)h >= nb) continue;
                if (!domtree_dominates(&dt, h, (int)bi)) continue;
                int li = hdr_to_loop[h];
                if (li < 0) {
                    loops = xrealloc(loops, (size_t)(nloops + 1) * sizeof(NatLoop));
                    li = nloops++;
                    loops[li].header = h;
                    loops[li].blocks = xmalloc(nb);
                    memset(loops[li].blocks, 0, nb);
                    loops[li].blocks[h] = 1;
                    loops[li].size = 1;
                    hdr_to_loop[h] = li;
                }
                size_t sp = 0;
                if (!loops[li].blocks[bi]) {
                    loops[li].blocks[bi] = 1;
                    loops[li].size++;
                    stk[sp++] = (int)bi;
                }
                while (sp > 0) {
                    int cur = stk[--sp];
                    for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                        int pr = cfg.blocks[cur].preds[pi];
                        if (pr >= 0 && (size_t)pr < nb && !loops[li].blocks[pr]) {
                            loops[li].blocks[pr] = 1;
                            loops[li].size++;
                            stk[sp++] = pr;
                        }
                    }
                }
            }
        }
        free(stk);
        free(hdr_to_loop);

        int did = 0;
        for (int li = 0; li < nloops && !did; li++) {
            int header = loops[li].header;
            const char *in_loop = loops[li].blocks;
            const CFGBlock *hb = &cfg.blocks[header];
            if (loops[li].size < 1 || loops[li].size > 6) continue;
            if (hb->end <= hb->start || fn->insts.data[hb->start].op != IR_LABEL)
                continue;
            int hdr_lbl = (int)fn->insts.data[hb->start].imm;
            if (hdr_lbl < 0) continue;

            int latch = -1, nlat = 0, npre = 0, pre = -1;
            for (size_t pi = 0; pi < hb->num_preds; pi++) {
                int p = hb->preds[pi];
                if (p < 0 || (size_t)p >= nb) continue;
                if (in_loop[p]) { latch = p; nlat++; }
                else { pre = p; npre++; }
            }
            if (nlat != 1 || npre != 1 || latch < 0 || pre < 0) continue;
            const CFGBlock *lb = &cfg.blocks[latch];
            const CFGBlock *pb = &cfg.blocks[pre];
            if (lb->end <= lb->start || pb->end <= pb->start) continue;
            /* Header must be the first loop block in program order so the
             * unrolled copies replace it in front of its preheader edge. */
            if (hb->start > lb->start) continue;

            const IRInst *term = &fn->insts.data[lb->end - 1];
            /* Bottom-tested: latch is `cmp; jcc header`.  Top-tested: the
             * compare sits in the header and the latch is `i += step; jmp header`.
             * Rotation leaves the short n=1 loops in the first form and the
             * n=3/4 early-exit loops in the second. */
            int top_test = 0;
            int exit_lbl = -1;
            int cont_lbl = -1;
            size_t cmp_i = (size_t)-1;
            size_t top_cbr = (size_t)-1;
            if (term->op == IR_CBR) {
                int tblk = cfg_find_label(&cfg, (int)term->imm);
                int fblk = cfg_find_label(&cfg, term->b);
                int to_hdr = (tblk == header);
                int from_false = (fblk == header);
                if (to_hdr == from_false) continue;
                exit_lbl = to_hdr ? term->b : (int)term->imm;
                if (exit_lbl < 0 || cfg_find_label(&cfg, exit_lbl) == header) continue;
                if (term->a < 0 || term->a >= nv || udef[term->a] < 0) continue;
                cmp_i = (size_t)udef[term->a];
                if (inst_blk[cmp_i] != latch) continue;
                const IRInst *cmp0 = &fn->insts.data[cmp_i];
                int cmp_ok = 0;
                if (to_hdr && cmp0->op == IR_LT) cmp_ok = 1;
                if (from_false && cmp0->op == IR_GE) cmp_ok = 1;
                if (!cmp_ok) continue;
            } else if (term->op == IR_BR && cfg_find_label(&cfg, (int)term->imm) == header) {
                const IRInst *ht = &fn->insts.data[hb->end - 1];
                if (ht->op != IR_CBR || ht->a < 0 || ht->a >= nv || udef[ht->a] < 0)
                    continue;
                int tblk = cfg_find_label(&cfg, (int)ht->imm);
                int fblk = cfg_find_label(&cfg, ht->b);
                if (tblk < 0 || fblk < 0) continue;
                int t_in = in_loop[tblk] ? 1 : 0;
                int f_in = in_loop[fblk] ? 1 : 0;
                if (t_in == f_in) continue;
                const IRInst *cmp0 = &fn->insts.data[udef[ht->a]];
                /* Enter the body while iv < limit. */
                int enter_true = 0;
                if (t_in && !f_in && cmp0->op == IR_LT) enter_true = 1;
                if (!t_in && f_in && cmp0->op == IR_GE) enter_true = 0;
                else if (!(t_in && !f_in && cmp0->op == IR_LT)) continue;
                (void)enter_true;
                exit_lbl = t_in ? ht->b : (int)ht->imm;
                cont_lbl = t_in ? (int)ht->imm : ht->b;
                if (exit_lbl < 0 || cont_lbl < 0) continue;
                cmp_i = (size_t)udef[ht->a];
                if (inst_blk[cmp_i] != header) continue;
                top_test = 1;
                top_cbr = hb->end - 1;
            } else continue;

            const IRInst *cmp = &fn->insts.data[cmp_i];
            if (cmp->is_float || cmp->is_unsigned) continue;
            if (cmp->width != 4 && cmp->width != 8) continue;

            IRValue iv = -1, limit_v = -1;
            if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->b]) {
                iv = cmp->a; limit_v = cmp->b;
            } else if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->a]) {
                iv = cmp->b; limit_v = cmp->a;
            } else continue;
            if (def_cnt[iv] != 2) continue;
            if (opt_val_float(fn, iv)) continue;
            int iv_w = opt_val_width(fn, iv);
            if (iv_w != 4 && iv_w != 8) continue;

            size_t copy_i = (size_t)-1, init_i = (size_t)-1, add_i = (size_t)-1;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->dst != iv || opt_op_vec_store(in->op)) continue;
                if (inst_blk[i] == latch) copy_i = i;
                else init_i = i;
            }
            if (copy_i == (size_t)-1 || init_i == (size_t)-1) continue;
            /* Bottom-tested compare reads the updated iv, so the copy is
             * above it.  Top-tested compare reads iv on entry; the copy is
             * in the latch, after the header test. */
            if (!top_test && copy_i >= cmp_i) continue;
            if (top_test && copy_i <= cmp_i) continue;
            const IRInst *cp = &fn->insts.data[copy_i];
            const IRInst *init = &fn->insts.data[init_i];
            if (cp->op != IR_COPY || cp->a < 0 || cp->a >= nv || udef[cp->a] < 0)
                continue;
            add_i = (size_t)udef[cp->a];
            if (inst_blk[add_i] != latch) continue;
            const IRInst *add = &fn->insts.data[add_i];
            if (add->op != IR_ADD || add->is_float || add->width != cmp->width)
                continue;
            int64_t step = 0;
            int have_step = 0;
            if (add->a == iv && add->b >= 0 && add->b < nv && is_const[add->b]) {
                step = cval[add->b]; have_step = 1;
            } else if (add->b == iv && add->a >= 0 && add->a < nv && is_const[add->a]) {
                step = cval[add->a]; have_step = 1;
            }
            if (!have_step || step < 1 || step > 4) continue;

            int64_t start = 0;
            int have_start = 0;
            if (init->op == IR_CONST && !init->is_float) {
                start = init->imm; have_start = 1;
            } else if (init->op == IR_COPY && init->a >= 0 && init->a < nv
                       && is_const[init->a]) {
                start = cval[init->a]; have_start = 1;
            }
            if (!have_start) continue;
            if (inst_blk[init_i] < 0 || in_loop[inst_blk[init_i]]) continue;
            if (!domtree_dominates(&dt, inst_blk[init_i], header)) continue;

            int64_t limit = cval[limit_v];
            if (limit <= start) continue;
            int64_t dist = limit - start;
            if (dist % step != 0) continue;
            int64_t trip = dist / step;
            if (trip < 1 || trip > 4) continue;

            /* Bottom-tested loops were rotated, so the preheader test is the
             * only proof that the body is not a do-while.  Top-tested loops
             * keep that test in the header; any edge into the header is fine
             * because iv's incoming value is the constant start. */
            const IRInst *gterm = &fn->insts.data[pb->end - 1];
            size_t guard_i = pb->end - 1;
            int guard_rewritable = 0;
            if (top_test) {
                guard_rewritable = 0;
            } else if (gterm->op == IR_BR && (int)gterm->imm == hdr_lbl) {
                guard_rewritable = 0;
            } else if (gterm->op == IR_CBR && gterm->a >= 0 && gterm->a < nv
                       && udef[gterm->a] >= 0) {
                int gt = cfg_find_label(&cfg, (int)gterm->imm);
                int gf = cfg_find_label(&cfg, gterm->b);
                if (gt != header || gf < 0) continue;
                if (cfg.blocks[gf].label != exit_lbl && (int)gterm->b != exit_lbl)
                    continue;
                const IRInst *gc = &fn->insts.data[udef[gterm->a]];
                if (gc->op != IR_LT || gc->is_float || gc->is_unsigned) continue;
                IRValue giv = -1, glim = -1;
                if (gc->a == iv && gc->b >= 0 && gc->b < nv && is_const[gc->b]) {
                    giv = gc->a; glim = gc->b;
                } else if (gc->b == iv && gc->a >= 0 && gc->a < nv && is_const[gc->a]) {
                    giv = gc->b; glim = gc->a;
                } else continue;
                (void)giv;
                if (cval[glim] != limit) continue;
                guard_rewritable = 1;
            } else continue;

            int body_real = 0, bad = 0;
            size_t first_loop = (size_t)-1;
            for (size_t b = 0; b < nb && !bad; b++) {
                if (!in_loop[b]) continue;
                for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++) {
                    const IRInst *in = &fn->insts.data[i];
                    if (first_loop == (size_t)-1) first_loop = i;
                    if (in->op == IR_DBG_VALUE || in->op == IR_LABEL) continue;
                    body_real++;
                    if (fu_bad_inst(in)) bad = 1;
                }
            }
            if (bad || body_real < 2 || body_real > 40) continue;
            if ((int64_t)body_real * trip > 96) continue;
            if (first_loop != hb->start) continue;

            /* Every other multi-def value is a second induction variable. */
            int other_phi = 0;
            for (int v = 0; v < nv && !other_phi; v++) {
                if (v == iv || def_cnt[v] <= 1) continue;
                for (size_t i = 0; i < fn->insts.len; i++) {
                    if (fn->insts.data[i].dst == v && inst_blk[i] >= 0
                        && in_loop[inst_blk[i]]) {
                        other_phi = 1; break;
                    }
                }
            }
            if (other_phi) continue;

            /* Loop-carried temps: a value defined in the loop must dominate
             * every use that stays in the loop. */
            int carried = 0;
            for (size_t i = 0; i < fn->insts.len && !carried; i++) {
                const IRInst *def = &fn->insts.data[i];
                if (def->dst < 0 || def->dst >= nv || def->dst == iv) continue;
                if (def->op == IR_DBG_VALUE || opt_op_vec_store(def->op)) continue;
                if (inst_blk[i] < 0 || !in_loop[inst_blk[i]]) continue;
                if (def_cnt[def->dst] != 1) { carried = 1; break; }
                IRValue v = def->dst;
                int db = inst_blk[i];
                for (size_t u = 0; u < fn->insts.len && !carried; u++) {
                    const IRInst *use = &fn->insts.data[u];
                    if (use->op == IR_LABEL || use->op == IR_BR || use->op == IR_DBG_VALUE)
                        continue;
                    int is_use = 0;
                    if (use->op != IR_ADDR && use->a == v) is_use = 1;
                    if (use->op != IR_CBR && use->b == v) is_use = 1;
                    if (use->op == IR_SELECT && use->c == v) is_use = 1;
                    if (!is_use) continue;
                    int ub = inst_blk[u];
                    if (ub < 0 || !in_loop[ub]) continue;
                    if (!domtree_dominates(&dt, db, ub) || (ub == db && u <= i))
                        carried = 1;
                }
            }
            if (carried) continue;

            if (fu_used_outside(fn, &cfg, &dt, in_loop, inst_blk, iv, header))
                continue;
            /* Omitted IV update / compare must not be live out. */
            if (fu_used_outside(fn, &cfg, &dt, in_loop, inst_blk, cp->a, header))
                continue;
            if (fu_used_outside(fn, &cfg, &dt, in_loop, inst_blk, cmp->dst, header))
                continue;

            IRValue live[8];
            int nlive = 0;
            int live_overflow = 0;
            for (size_t i = 0; i < fn->insts.len && !live_overflow; i++) {
                const IRInst *def = &fn->insts.data[i];
                if (def->dst < 0 || def->dst >= nv || def->dst == iv) continue;
                if (inst_blk[i] < 0 || !in_loop[inst_blk[i]]) continue;
                if (i == add_i || i == copy_i || i == cmp_i) continue;
                if (!fu_used_outside(fn, &cfg, &dt, in_loop, inst_blk, def->dst, header))
                    continue;
                if (nlive >= 8) { live_overflow = 1; break; }
                live[nlive++] = def->dst;
            }
            if (live_overflow) continue;

            /* Outside targets of every loop branch must be real labels. */
            int labels_ok = 1;
            for (size_t b = 0; b < nb && labels_ok; b++) {
                if (!in_loop[b]) continue;
                const CFGBlock *blk = &cfg.blocks[b];
                if (blk->end <= blk->start) { labels_ok = 0; break; }
                const IRInst *last = &fn->insts.data[blk->end - 1];
                if (last->op == IR_CBR) {
                    int tl = (int)last->imm, fl = last->b;
                    int tb = cfg_find_label(&cfg, tl);
                    int fb = cfg_find_label(&cfg, fl);
                    if (tb >= 0 && !in_loop[tb] && tl < 0) labels_ok = 0;
                    if (fb >= 0 && !in_loop[fb] && fl < 0) labels_ok = 0;
                    if (tb < 0 || fb < 0) labels_ok = 0;
                } else if (last->op == IR_BR) {
                    int tb = cfg_find_label(&cfg, (int)last->imm);
                    if (tb < 0) labels_ok = 0;
                } else if (!fu_is_term(last->op)) {
                    if (blk->num_succs != 1) labels_ok = 0;
                    else if (cfg.blocks[blk->succs[0]].label < 0
                             && !in_loop[blk->succs[0]])
                        labels_ok = 0;
                } else labels_ok = 0;
            }
            if (!labels_ok) continue;

            /* Materialise per-iteration labels.  Iteration 0 keeps the
             * original labels so the preheader edge still lands on it. */
            int lbl_cap = fn->next_label_id;
            if (lbl_cap < hdr_lbl + 1) lbl_cap = hdr_lbl + 1;
            for (size_t b = 0; b < nb; b++) {
                int lbll = cfg.blocks[b].label;
                if (lbll >= lbl_cap) lbl_cap = lbll + 1;
            }
            int *labmap = xmalloc((size_t)trip * (size_t)lbl_cap * sizeof(int));
            for (int i = 0; i < trip * lbl_cap; i++) labmap[i] = -1;
            for (size_t b = 0; b < nb; b++) {
                if (!in_loop[b]) continue;
                int lbll = cfg.blocks[b].label;
                if (lbll < 0 || lbll >= lbl_cap) continue;
                labmap[lbll] = lbll;
                for (int k = 1; k < trip; k++)
                    labmap[k * lbl_cap + lbll] = fn->next_label_id++;
            }

            int *def_at = xmalloc((size_t)nv * sizeof(int));
            for (int v = 0; v < nv; v++) def_at[v] = -1;
            char *omit = xmalloc(fn->insts.len);
            memset(omit, 0, fn->insts.len);
            omit[add_i] = 1;
            omit[copy_i] = 1;
            omit[cmp_i] = 1;
            if (top_cbr != (size_t)-1) omit[top_cbr] = 1;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->dst >= 0 && in->dst < nv && inst_blk[i] >= 0
                    && in_loop[inst_blk[i]] && !omit[i])
                    def_at[in->dst] = (int)i;
            }

            IRInstArray out;
            out.cap = fn->insts.len + (size_t)body_real * (size_t)trip + 64;
            out.len = 0;
            out.data = xmalloc(out.cap * sizeof(IRInst));

            int emitted_loop = 0;
            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                int b = inst_blk[ii];
                if (b >= 0 && in_loop[b]) {
                    if (!emitted_loop) {
                        emitted_loop = 1;
                        for (int k = 0; k < trip; k++) {
                            IRValue *vmap = xmalloc((size_t)nv * sizeof(IRValue));
                            for (int v = 0; v < nv; v++) vmap[v] = v;
                            int64_t iv_here = start + (int64_t)k * step;
                            IRValue ck = fn->next_value_id++;
                            opt_set_value_meta(fn, ck, iv_w, 0, 0);
                            vmap[iv] = ck;
                            for (int v = 0; v < nv; v++) {
                                if (def_at[v] < 0) continue;
                                IRValue nd = fn->next_value_id++;
                                opt_set_value_meta(fn, nd,
                                                   opt_val_width(fn, v),
                                                   opt_val_unsigned(fn, v),
                                                   opt_val_float(fn, v));
                                vmap[v] = nd;
                            }
                            for (size_t bb = 0; bb < nb; bb++) {
                                if (!in_loop[bb]) continue;
                                const CFGBlock *blk = &cfg.blocks[bb];
                                int saw_term = 0;
                                for (size_t j = blk->start; j < blk->end; j++) {
                                    const IRInst *orig = &fn->insts.data[j];
                                    if (orig->op == IR_DBG_VALUE) continue;
                                    if (orig->op == IR_LABEL) {
                                        int ml = orig->imm >= 0 && orig->imm < lbl_cap
                                                 ? labmap[k * lbl_cap + (int)orig->imm]
                                                 : (int)orig->imm;
                                        if (ml < 0) ml = (int)orig->imm;
                                        opt_push_inst(&out, opt_make_inst(
                                            IR_LABEL, -1, -1, -1, ml, 0, 0, 0, orig->loc));
                                        if ((int)bb == header) {
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_CONST, ck, -1, -1, iv_here, iv_w,
                                                0, 0, orig->loc));
                                        }
                                        continue;
                                    }
                                    if (top_cbr != (size_t)-1 && j == top_cbr) {
                                        int tgt = cont_lbl;
                                        if (cont_lbl >= 0 && cont_lbl < lbl_cap
                                            && labmap[k * lbl_cap + cont_lbl] >= 0)
                                            tgt = labmap[k * lbl_cap + cont_lbl];
                                        opt_push_inst(&out, opt_make_inst(
                                            IR_BR, -1, -1, -1, tgt, 0, 0, 0, orig->loc));
                                        saw_term = 1;
                                        continue;
                                    }
                                    if (omit[j]) continue;
                                    int is_back = ((int)bb == latch && j == lb->end - 1);
                                    if (is_back) {
                                        int go_next = (k + 1 < trip);
                                        int tgt;
                                        if (go_next) {
                                            tgt = labmap[(k + 1) * lbl_cap + hdr_lbl];
                                            if (tgt < 0) tgt = hdr_lbl;
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, tgt, 0, 0, 0, orig->loc));
                                        } else {
                                            int need = 0;
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db >= 0 && domtree_dominates(&dt, db, latch))
                                                    need = 1;
                                            }
                                            if (!need) {
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_BR, -1, -1, -1, exit_lbl,
                                                    0, 0, 0, orig->loc));
                                            } else {
                                                int land = fn->next_label_id++;
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_BR, -1, -1, -1, land, 0, 0, 0, orig->loc));
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_LABEL, -1, -1, -1, land, 0, 0, 0, orig->loc));
                                                for (int s = 0; s < nlive; s++) {
                                                    int di = def_at[live[s]];
                                                    int db = di >= 0 ? inst_blk[di] : -1;
                                                    if (db < 0 || !domtree_dominates(&dt, db, latch))
                                                        continue;
                                                    opt_push_inst(&out, opt_make_inst(
                                                        IR_COPY, live[s], vmap[live[s]], -1, 0,
                                                        opt_val_width(fn, live[s]),
                                                        opt_val_unsigned(fn, live[s]),
                                                        0, orig->loc));
                                                }
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_BR, -1, -1, -1, exit_lbl,
                                                    0, 0, 0, orig->loc));
                                            }
                                        }
                                        saw_term = 1;
                                        continue;
                                    }
                                    if (fu_is_term(orig->op) && orig->op == IR_CBR) {
                                        int tl = (int)orig->imm, fl = orig->b;
                                        int tb = cfg_find_label(&cfg, tl);
                                        int fb = cfg_find_label(&cfg, fl);
                                        int t_in = (tb >= 0 && in_loop[tb]);
                                        int f_in = (fb >= 0 && in_loop[fb]);
                                        int new_t = tl, new_f = fl;
                                        if (t_in && tl >= 0 && tl < lbl_cap
                                            && labmap[k * lbl_cap + tl] >= 0)
                                            new_t = labmap[k * lbl_cap + tl];
                                        if (f_in && fl >= 0 && fl < lbl_cap
                                            && labmap[k * lbl_cap + fl] >= 0)
                                            new_f = labmap[k * lbl_cap + fl];
                                        /* Landings for outside edges so live-outs
                                         * are defined on that path only. */
                                        int land_t = -1, land_f = -1;
                                        IRInst br = fu_dup(orig);
                                        fu_apply_ops(&br, vmap, nv);
                                        if (!t_in) {
                                            int need = 0;
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db >= 0 && domtree_dominates(&dt, db, (int)bb)
                                                    && !(db == (int)bb && di >= (int)j))
                                                    need = 1;
                                            }
                                            if (need) {
                                                land_t = fn->next_label_id++;
                                                new_t = land_t;
                                            }
                                        }
                                        if (!f_in) {
                                            int need = 0;
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db >= 0 && domtree_dominates(&dt, db, (int)bb)
                                                    && !(db == (int)bb && di >= (int)j))
                                                    need = 1;
                                            }
                                            if (need) {
                                                land_f = fn->next_label_id++;
                                                new_f = land_f;
                                            }
                                        }
                                        br.imm = new_t;
                                        br.b = new_f;
                                        opt_push_inst(&out, br);
                                        if (land_t >= 0) {
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_LABEL, -1, -1, -1, land_t, 0, 0, 0, orig->loc));
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db < 0 || !domtree_dominates(&dt, db, (int)bb)
                                                    || (db == (int)bb && di >= (int)j))
                                                    continue;
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_COPY, live[s], vmap[live[s]], -1, 0,
                                                    opt_val_width(fn, live[s]),
                                                    opt_val_unsigned(fn, live[s]),
                                                    0, orig->loc));
                                            }
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, tl, 0, 0, 0, orig->loc));
                                        }
                                        if (land_f >= 0) {
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_LABEL, -1, -1, -1, land_f, 0, 0, 0, orig->loc));
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db < 0 || !domtree_dominates(&dt, db, (int)bb)
                                                    || (db == (int)bb && di >= (int)j))
                                                    continue;
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_COPY, live[s], vmap[live[s]], -1, 0,
                                                    opt_val_width(fn, live[s]),
                                                    opt_val_unsigned(fn, live[s]),
                                                    0, orig->loc));
                                            }
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, fl, 0, 0, 0, orig->loc));
                                        }
                                        saw_term = 1;
                                        continue;
                                    }
                                    if (fu_is_term(orig->op) && orig->op == IR_BR) {
                                        int tl = (int)orig->imm;
                                        int tb = cfg_find_label(&cfg, tl);
                                        int t_in = (tb >= 0 && in_loop[tb]);
                                        int tgt = tl;
                                        if (t_in && tl >= 0 && tl < lbl_cap
                                            && labmap[k * lbl_cap + tl] >= 0)
                                            tgt = labmap[k * lbl_cap + tl];
                                        int need = 0;
                                        if (!t_in) {
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db >= 0 && domtree_dominates(&dt, db, (int)bb))
                                                    need = 1;
                                            }
                                        }
                                        if (need) {
                                            int land = fn->next_label_id++;
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, land, 0, 0, 0, orig->loc));
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_LABEL, -1, -1, -1, land, 0, 0, 0, orig->loc));
                                            for (int s = 0; s < nlive; s++) {
                                                int di = def_at[live[s]];
                                                int db = di >= 0 ? inst_blk[di] : -1;
                                                if (db < 0 || !domtree_dominates(&dt, db, (int)bb))
                                                    continue;
                                                opt_push_inst(&out, opt_make_inst(
                                                    IR_COPY, live[s], vmap[live[s]], -1, 0,
                                                    opt_val_width(fn, live[s]),
                                                    opt_val_unsigned(fn, live[s]),
                                                    0, orig->loc));
                                            }
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, tl, 0, 0, 0, orig->loc));
                                        } else {
                                            opt_push_inst(&out, opt_make_inst(
                                                IR_BR, -1, -1, -1, tgt, 0, 0, 0, orig->loc));
                                        }
                                        saw_term = 1;
                                        continue;
                                    }
                                    IRInst ci = fu_dup(orig);
                                    IRValue old_dst = ci.dst;
                                    fu_apply_ops(&ci, vmap, nv);
                                    if (old_dst >= 0 && old_dst < nv) ci.dst = vmap[old_dst];
                                    opt_push_inst(&out, ci);
                                }
                                if (!saw_term && blk->num_succs == 1) {
                                    int sb = blk->succs[0];
                                    int sl = cfg.blocks[sb].label;
                                    int tgt = sl;
                                    if (in_loop[sb] && sl >= 0 && sl < lbl_cap
                                        && labmap[k * lbl_cap + sl] >= 0)
                                        tgt = labmap[k * lbl_cap + sl];
                                    if (tgt >= 0) {
                                        SourceLoc loc = fn->insts.data[blk->end - 1].loc;
                                        opt_push_inst(&out, opt_make_inst(
                                            IR_BR, -1, -1, -1, tgt, 0, 0, 0, loc));
                                    }
                                }
                                (void)saw_term;
                            }
                            free(vmap);
                        }
                    }
                    opt_free_inst_aux(&fn->insts.data[ii]);
                    continue;
                }
                if (guard_rewritable && ii == guard_i) {
                    IRInst br = fn->insts.data[ii];
                    br.op = IR_BR;
                    br.a = -1;
                    br.b = -1;
                    br.imm = hdr_lbl;
                    opt_push_inst(&out, br);
                    continue;
                }
                opt_push_inst(&out, fn->insts.data[ii]);
            }

            free(fn->insts.data);
            fn->insts = out;
            free(labmap);
            free(def_at);
            free(omit);
            did = 1;
            total = 1;
        }

        for (int i = 0; i < nloops; i++) free(loops[i].blocks);
        free(loops);
        free(inst_blk);
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        domtree_free(&dt);
        cfg_free(&cfg);
        if (!did) break;
    }
    return total;
}

/* Fold `load` of a readonly global (string literal / rodata constant) at a
 * constant byte offset into an integer CONST.  Safe because those objects
 * are immutable; stores through a cast are undefined.  Runs at -O2 only. */
static int ro_addr(const IRFunction *fn, const int *udef, const char *is_const,
                   const int64_t *cval, IRValue p, const char **name, int64_t *off) {
    int64_t o = 0;
    IRValue cur = p;
    int nv = fn->next_value_id;
    for (int d = 0; d < 12; d++) {
        if (cur < 0 || cur >= nv || udef[cur] < 0) return 0;
        const IRInst *in = &fn->insts.data[udef[cur]];
        if (in->op == IR_COPY && in->a >= 0) { cur = in->a; continue; }
        if (in->op == IR_GADDR && in->call_name && !in->is_volatile) {
            *name = in->call_name;
            *off = o;
            return 1;
        }
        if (in->op == IR_ADD && !in->is_float) {
            if (in->b >= 0 && in->b < nv && is_const[in->b]) {
                o += cval[in->b]; cur = in->a; continue;
            }
            if (in->a >= 0 && in->a < nv && is_const[in->a]) {
                o += cval[in->a]; cur = in->b; continue;
            }
            return 0;
        }
        if (in->op == IR_SUB && !in->is_float && in->b >= 0 && in->b < nv
            && is_const[in->b]) {
            o -= cval[in->b]; cur = in->a; continue;
        }
        return 0;
    }
    return 0;
}

static const IRGlobal *ro_find(const IRModule *ir, const char *name) {
    if (!ir || !name) return NULL;
    for (size_t i = 0; i < ir->aliases.len; i++) {
        if ((ir->aliases.data[i].name && strcmp(ir->aliases.data[i].name, name) == 0)
            || (ir->aliases.data[i].target && strcmp(ir->aliases.data[i].target, name) == 0))
            return NULL;
    }
    for (size_t i = 0; i < ir->globals.len; i++) {
        const IRGlobal *g = &ir->globals.data[i];
        if (!g->name || strcmp(g->name, name) != 0) continue;
        if (!g->is_readonly || g->is_tls || g->is_weak || !g->init_bytes || g->size <= 0)
            return NULL;
        return g;
    }
    return NULL;
}

static int opt_fold_ro_load(const IRModule *ir, IRFunction *fn) {
    if (!g_opt_o2_mode || !ir || !fn || fn->next_value_id <= 0 || fn->insts.len == 0)
        return 0;
    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_LOAD_PTR && in->op != IR_LOAD) continue;
        if (in->is_volatile || in->is_float) continue;
        /* A float-class load folds its bits into an integer CONST whose
         * value metadata still says float: XMM RA homes it but the CONST
         * materializes in a GP register, leaving the XMM home undefined
         * (rintf TWO23 compare read a clobbered xmm1).  Skip those. */
        if (in->dst >= 0 && opt_val_float(fn, in->dst)) continue;
        int w = in->width;
        if (w != 1 && w != 2 && w != 4) continue;
        const char *name = NULL;
        int64_t off = 0;
        if (!ro_addr(fn, udef, is_const, cval, in->a, &name, &off)) continue;
        const IRGlobal *g = ro_find(ir, name);
        if (!g) continue;
        if (off < 0 || off + w > g->size) continue;
        int overlap = 0;
        for (int f = 0; f < g->num_fixups; f++) {
            int fo = g->fixups[f].offset;
            if (off < (int64_t)fo + 8 && off + w > fo) { overlap = 1; break; }
        }
        if (overlap) continue;
        uint64_t u = 0;
        for (int b = 0; b < w; b++)
            u |= (uint64_t)(unsigned char)g->init_bytes[off + b] << (8 * b);
        if (!in->is_unsigned) {
            uint64_t sign = 1ULL << (w * 8 - 1);
            uint64_t mask = (w == 4) ? 0xFFFFFFFFULL : ((1ULL << (w * 8)) - 1);
            if (u & sign) u |= ~mask;
        }
        in->op = IR_CONST;
        in->a = -1;
        in->b = -1;
        in->imm = (int64_t)u;
        in->is_float = 0;
        changed = 1;
    }
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    return changed;
}

/* ---- never-stored static load fold (gcc -O1) ---- */

static int imm_asm_mentions(const char *tmpl, const char *sym) {
    if (!tmpl || !sym || !sym[0]) return 0;
    size_t n = strlen(sym);
    for (const char *p = tmpl; *p; p++) {
        if ((unsigned char)p[0] != (unsigned char)sym[0]) continue;
        if (strncmp(p, sym, n) != 0) continue;
        if (p > tmpl) {
            unsigned char c = (unsigned char)p[-1];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '_')
                continue;
        }
        unsigned char d = (unsigned char)p[n];
        if ((d >= 'a' && d <= 'z') || (d >= 'A' && d <= 'Z')
            || (d >= '0' && d <= '9') || d == '_')
            continue;
        return 1;
    }
    return 0;
}

/* GADDR of a static data object is load-only when every use is LOAD(_PTR),
 * a COPY/ADD/SUB that only feeds further load-only uses (constant GEP), or
 * DBG_VALUE.  Passing the address to a call/asm/store/return escapes it. */
static int opt_gaddr_only_load_chain(const IRFunction *fn, IRValue v, int depth) {
    int nv = fn->next_value_id;
    if (v < 0 || v >= nv || depth > 8) return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        int uses = 0;
        if (in->op != IR_ADDR && in->a == v) uses = 1;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == v)
            uses = 1;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == v) uses = 1;
        if (in->op == IR_RETURN && in->d == v) uses = 1;
        if (in->op == IR_CALL && in->call_callee == v) return 0;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] == v) return 0;
        }
        if (!uses) continue;
        if ((in->op == IR_LOAD_PTR || in->op == IR_LOAD) && in->a == v)
            continue;
        if ((in->op == IR_COPY || in->op == IR_ADD || in->op == IR_SUB)
            && in->dst >= 0) {
            if (!opt_gaddr_only_load_chain(fn, in->dst, depth + 1))
                return 0;
            continue;
        }
        return 0;
    }
    return 1;
}

/* Module-wide: static object never stored; address only used to load. */
static int opt_static_never_stored_load_only(const IRModule *ir, const char *name) {
    if (!ir || !name) return 0;
    for (size_t fi = 0; fi < ir->functions.len; fi++) {
        const IRFunction *f = &ir->functions.data[fi];
        int fnv = f->next_value_id;
        if (fnv <= 0) continue;
        int *fdef = xmalloc((size_t)fnv * sizeof(int));
        int *fudef = xmalloc((size_t)fnv * sizeof(int));
        char *fconst = xmalloc((size_t)fnv);
        int64_t *fcval = xmalloc((size_t)fnv * sizeof(int64_t));
        opt_build_def_counts(f, fdef, fudef, fconst, fcval);
        int bad = 0;
        for (size_t i = 0; i < f->insts.len && !bad; i++) {
            const IRInst *in = &f->insts.data[i];
            if (in->op == IR_STORE_PTR || in->op == IR_STORE) {
                MemKey sk;
                if (in->op == IR_STORE) {
                    memset(&sk, 0, sizeof(sk));
                    sk.obj_kind = 2;
                    sk.base_v = in->a;
                    sk.idx_v = -1;
                } else {
                    mem_decompose_ptr(f, fudef, fconst, fcval, in->a, &sk);
                }
                if (sk.obj_kind == 1 && sk.gname && strcmp(sk.gname, name) == 0)
                    bad = 1;
            }
            if (in->op == IR_ASM) {
                if (imm_asm_mentions(in->call_name, name)) bad = 1;
                if (in->asm_clobbers && imm_asm_mentions(in->asm_clobbers, name))
                    bad = 1;
            }
        }
        for (size_t i = 0; i < f->insts.len && !bad; i++) {
            const IRInst *ga = &f->insts.data[i];
            if ((ga->op != IR_GADDR && ga->op != IR_GADDR_TLS) || !ga->call_name
                || strcmp(ga->call_name, name) != 0)
                continue;
            if (ga->op == IR_GADDR_TLS || ga->dst < 0
                || !opt_gaddr_only_load_chain(f, ga->dst, 0))
                bad = 1;
        }
        free(fdef); free(fudef); free(fconst); free(fcval);
        if (bad) return 0;
    }
    return 1;
}

static const IRGlobal *imm_static_find(const IRModule *ir, const char *name) {
    if (!ir || !name) return NULL;
    for (size_t i = 0; i < ir->aliases.len; i++) {
        if ((ir->aliases.data[i].name && strcmp(ir->aliases.data[i].name, name) == 0)
            || (ir->aliases.data[i].target && strcmp(ir->aliases.data[i].target, name) == 0))
            return NULL;
    }
    for (size_t i = 0; i < ir->globals.len; i++) {
        const IRGlobal *g = &ir->globals.data[i];
        if (!g->name || strcmp(g->name, name) != 0) continue;
        if (!g->is_static || g->is_tls || g->is_weak || g->is_used)
            return NULL;
        if (!g->init_bytes || g->size <= 0) return NULL;
        if (g->is_readonly) return g;
        if (!opt_static_never_stored_load_only(ir, name)) return NULL;
        return g;
    }
    return NULL;
}

/* Fold load of a never-stored file-scope static at a constant byte offset
 * into an integer CONST.  gcc -O1 does this without requiring `const`. */
static int opt_fold_imm_static_load(const IRModule *ir, IRFunction *fn) {
    if (!ir || !fn || fn->next_value_id <= 0 || fn->insts.len == 0)
        return 0;
    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_LOAD_PTR && in->op != IR_LOAD) continue;
        if (in->is_volatile || in->is_float) continue;
        /* A float-class load folds its bits into an integer CONST whose
         * value metadata still says float: XMM RA homes it but the CONST
         * materializes in a GP register, leaving the XMM home undefined
         * (rintf TWO23 compare read a clobbered xmm1).  Skip those. */
        if (in->dst >= 0 && opt_val_float(fn, in->dst)) continue;
        int w = in->width;
        if (w != 1 && w != 2 && w != 4) continue;
        const char *name = NULL;
        int64_t off = 0;
        if (!ro_addr(fn, udef, is_const, cval, in->a, &name, &off)) continue;
        const IRGlobal *g = imm_static_find(ir, name);
        if (!g) continue;
        if (off < 0 || off + w > g->size) continue;
        int overlap = 0;
        for (int f = 0; f < g->num_fixups; f++) {
            int fo = g->fixups[f].offset;
            if (off < (int64_t)fo + 8 && off + w > fo) { overlap = 1; break; }
        }
        if (overlap) continue;
        uint64_t u = 0;
        for (int b = 0; b < w; b++)
            u |= (uint64_t)(unsigned char)g->init_bytes[off + b] << (8 * b);
        if (!in->is_unsigned) {
            uint64_t sign = 1ULL << (w * 8 - 1);
            uint64_t mask = (w == 4) ? 0xFFFFFFFFULL : ((1ULL << (w * 8)) - 1);
            if (u & sign) u |= ~mask;
        }
        in->op = IR_CONST;
        in->a = -1;
        in->b = -1;
        in->imm = (int64_t)u;
        in->is_float = 0;
        changed = 1;
    }
    free(def_cnt);
    free(udef);
    free(is_const);
    free(cval);
    return changed;
}

static int opt_build_ipa_clobbers(const IRModule *ir, const char ***names_out,
                                  uint32_t **gp_out, uint32_t **xmm_out) {
    int n = 0;
    for (size_t i = 0; i < ir->functions.len; i++)
        if (opt_ipa_fn_eligible(&ir->functions.data[i])) n++;
    if (n == 0) {
        *names_out = NULL;
        *gp_out = NULL;
        *xmm_out = NULL;
        return 0;
    }
    const char **names = xmalloc((size_t)n * sizeof(*names));
    uint32_t *gp = xmalloc((size_t)n * sizeof(*gp));
    uint32_t *xmm = xmalloc((size_t)n * sizeof(*xmm));
    int j = 0;
    for (size_t i = 0; i < ir->functions.len; i++) {
        IRFunction *fn = &ir->functions.data[i];
        if (!opt_ipa_fn_eligible(fn)) continue;
        names[j] = fn->name;
        opt_fn_ipa_clobbers(fn, &gp[j], &xmm[j]);
        j++;
    }
    *names_out = names;
    *gp_out = gp;
    *xmm_out = xmm;
    return n;
}

/* A rotated strlen:
 *   if (s[0] == 0) goto exit;          // header, i == 0
 *   do { i++; } while (s[i] != 0);     // self-loop, exit i == strlen(s)
 * Replace the self-loop with i = strlen(s).  The empty-string path keeps
 * i == 0.  The runtime strlen is a word scan; the byte loop is not. */
static int strlen_ptr_of(IRFunction *fn, const int *udef, const char *is_const,
                         const int64_t *cval, IRValue ptr, IRValue *idx_out,
                         IRValue *base_out, int *kind_out, int64_t *off_out) {
    MemKey k;
    mem_decompose_ptr(fn, udef, is_const, cval, ptr, &k);
    if (k.idx_v < 0 || k.idx_scale != 1) return 0;
    if (k.off < -4096 || k.off > 4096) return 0;
    *idx_out = k.idx_v;
    *off_out = k.off;
    *kind_out = k.obj_kind;
    if (k.obj_kind == 0 && k.base_v >= 0) {
        *base_out = k.base_v;
        return 1;
    }
    if (k.obj_kind == 2 && k.base_v >= 0) {
        *base_out = k.base_v;
        return 1;
    }
    if (k.obj_kind == 1 && k.gname) {
        /* Stash the name by using the GADDR value if one already exists.
         * A fresh GADDR is emitted at the call.  base_out stays -1 and the
         * name is recovered from the load pointer's decompose at emit time
         * — callers pass the original pointer only for kind 0/2. */
        *base_out = -1;
        return 0;
    }
    return 0;
}

static int opt_strlen_idiom(IRFunction *fn) {
    if (!fn || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;
    int changed = 0;
    for (int pass = 0; pass < 4; pass++) {
        int nv = fn->next_value_id;
        if (nv <= 0) return changed;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        if (cfg.num < 2) { cfg_free(&cfg); return changed; }
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

        int hit = 0;
        for (size_t bi = 0; bi < cfg.num && !hit; bi++) {
            const CFGBlock *L = &cfg.blocks[bi];
            if (L->end <= L->start + 3) continue;
            if (fn->insts.data[L->start].op != IR_LABEL) continue;
            int llbl = (int)fn->insts.data[L->start].imm;
            const IRInst *term = &fn->insts.data[L->end - 1];
            if (term->op != IR_CBR) continue;
            int back = -1, exit_lbl = -1;
            if ((int)term->imm == llbl) { back = 1; exit_lbl = term->b; }
            else if (term->b == llbl) { back = 0; exit_lbl = (int)term->imm; }
            else continue;
            if (exit_lbl < 0 || exit_lbl == llbl) continue;
            /* Continue while the loaded byte is non-zero. */
            if (term->a < 0 || term->a >= nv || udef[term->a] < 0) continue;
            const IRInst *cmp = &fn->insts.data[udef[term->a]];
            if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;
            int zf = 0, of = 0;
            int64_t zv = 0, ov = 0;
            /* is_const is a byte flag; cval holds the immediate. */
            if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a]) { zf = 1; zv = cval[cmp->a]; }
            if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b]) { of = 1; ov = cval[cmp->b]; }
            IRValue loaded = -1;
            if (zf && zv == 0) loaded = cmp->b;
            else if (of && ov == 0) loaded = cmp->a;
            else continue;
            /* back-edge taken iff byte != 0. */
            int cont_if_ne = (cmp->op == IR_NE && back == 1)
                          || (cmp->op == IR_EQ && back == 0);
            if (!cont_if_ne) continue;

            IRValue phi = -1, i_next = -1;
            int inc_ok = 0, bad = 0, nload = 0;
            IRValue base = -1;
            int base_kind = -1;
            int64_t base_off = 0;
            IRValue load_idx = -1;
            for (size_t ii = L->start + 1; ii < L->end - 1 && !bad; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                switch (in->op) {
                case IR_LABEL: case IR_CONST: case IR_DBG_VALUE:
                    break;
                case IR_COPY:
                case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
                case IR_EQ: case IR_NE:
                    break;
                case IR_ADD:
                    if (in->is_float) { bad = 1; break; }
                    /* Address arithmetic is wider than the index add. */
                    if (in->width != 4) break;
                    if (in->dst >= 0 && def_cnt[in->dst] == 1) {
                        IRValue v = in->a, c = in->b;
                        int64_t step = 0;
                        if (c >= 0 && c < nv && is_const[c] && cval[c] == 1) {
                            step = 1; 
                        } else if (v >= 0 && v < nv && is_const[v] && cval[v] == 1
                                   && in->op == IR_ADD) {
                            IRValue t = v; v = c; c = t; step = 1;
                        }
                        if (step == 1 && v >= 0 && def_cnt[v] == 2
                            && opt_val_width(fn, v) == 4) {
                            if (inc_ok) { bad = 1; break; }
                            phi = v;
                            i_next = in->dst;
                            inc_ok = 1;
                        }
                    }
                    break;
                case IR_LOAD_PTR:
                    if (in->is_volatile || in->is_float || in->width != 1) {
                        bad = 1; break;
                    }
                    {
                        IRValue idx = -1, bse = -1;
                        int kind = -1;
                        int64_t off = 0;
                        if (!strlen_ptr_of(fn, udef, is_const, cval, in->a,
                                           &idx, &bse, &kind, &off)) {
                            bad = 1; break;
                        }
                        if (base < 0 && base_kind < 0) {
                            base = bse;
                            base_kind = kind;
                            base_off = off;
                        } else if (base != bse || base_kind != kind || base_off != off) {
                            bad = 1; break;
                        }
                        load_idx = idx;
                        nload++;
                    }
                    break;
                default:
                    bad = 1;
                    break;
                }
            }
            if (bad || !inc_ok || phi < 0 || nload != 1 || base_kind < 0) continue;
            /* Load must use the post-increment index, so the exit value of
             * phi is the NUL index. */
            IRValue idx_root = load_idx;
            for (int hop = 0; hop < 4 && idx_root != i_next && idx_root != phi; hop++) {
                if (idx_root < 0 || idx_root >= nv || udef[idx_root] < 0) break;
                const IRInst *id = &fn->insts.data[udef[idx_root]];
                if (id->op != IR_COPY && id->op != IR_SEXT && id->op != IR_ZEXT)
                    break;
                idx_root = id->a;
            }
            /* The load names the phi.  It observes the increment only when it
             * sits after the phi's copy in this block (post-increment scan).
             * That is the rotated form: exit phi == NUL index == strlen. */
            int load_after_phi = 0;
            int saw_phi_copy = 0;
            for (size_t ii = L->start + 1; ii < L->end - 1; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_COPY && in->dst == phi) saw_phi_copy = 1;
                if (in->op == IR_LOAD_PTR && in->width == 1 && saw_phi_copy)
                    load_after_phi = 1;
            }
            if (!(idx_root == i_next || (idx_root == phi && load_after_phi))) continue;
            /* The byte compared is the load (through casts). */
            IRValue ld_root = loaded;
            int load_dst = -1;
            for (size_t ii = L->start + 1; ii < L->end - 1; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->op == IR_LOAD_PTR && in->dst >= 0) load_dst = in->dst;
            }
            for (int hop = 0; hop < 4 && ld_root != load_dst; hop++) {
                if (ld_root < 0 || ld_root >= nv || udef[ld_root] < 0) break;
                const IRInst *id = &fn->insts.data[udef[ld_root]];
                if (id->op != IR_COPY && id->op != IR_SEXT && id->op != IR_ZEXT
                    && id->op != IR_TRUNC)
                    break;
                ld_root = id->a;
            }
            if (load_dst < 0 || ld_root != load_dst) continue;

            /* Header predecessor: tests base[phi] == 0 and either exits or
             * enters L.  Phi's other def is a constant 0. */
            int header = -1, npred = 0;
            for (size_t pi = 0; pi < L->num_preds; pi++) {
                int p = L->preds[pi];
                if (p < 0 || (size_t)p >= cfg.num || p == (int)bi) continue;
                header = p;
                npred++;
            }
            if (npred != 1 || header < 0) continue;
            /* The peeled test must be `s[phi] == 0`, same base. */
            {
                int hdr_load = 0;
                const CFGBlock *HB = &cfg.blocks[header];
                for (size_t ii = HB->start; ii < HB->end; ii++) {
                    const IRInst *in = &fn->insts.data[ii];
                    if (in->op != IR_LOAD_PTR || in->width != 1) continue;
                    IRValue idx = -1, bse = -1;
                    int kind = -1;
                    int64_t off = 0;
                    if (!strlen_ptr_of(fn, udef, is_const, cval, in->a,
                                       &idx, &bse, &kind, &off))
                        continue;
                    if (bse != base || kind != base_kind || off != base_off) continue;
                    IRValue r = idx;
                    for (int hop = 0; hop < 4 && r != phi; hop++) {
                        if (r < 0 || r >= nv || udef[r] < 0) break;
                        const IRInst *id = &fn->insts.data[udef[r]];
                        if (id->op != IR_COPY && id->op != IR_SEXT && id->op != IR_ZEXT)
                            break;
                        r = id->a;
                    }
                    if (r == phi) hdr_load = 1;
                }
                if (!hdr_load) continue;
            }
            const CFGBlock *H = &cfg.blocks[header];
            if (H->end <= H->start) continue;
            const IRInst *ht = &fn->insts.data[H->end - 1];
            if (ht->op != IR_CBR) continue;
            int h_to_l = ((int)ht->imm == llbl) || (ht->b == llbl);
            int h_to_x = ((int)ht->imm == exit_lbl) || (ht->b == exit_lbl);
            if (!h_to_l || !h_to_x) continue;

            int init0 = 0;
            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                const IRInst *in = &fn->insts.data[ii];
                if (in->dst != phi) continue;
                int in_l = (ii >= L->start && ii < L->end);
                if (in_l) continue;
                if (in->op == IR_CONST && in->imm == 0) init0 = 1;
                else if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                         && is_const[in->a] && cval[in->a] == 0)
                    init0 = 1;
            }
            if (!init0) continue;
            /* Base must not be defined inside the loop. */
            if (base_kind == 0 && base >= 0 && base < nv && udef[base] >= 0) {
                int di = udef[base];
                if (di >= (int)L->start && di < (int)L->end) continue;
            }

            SourceLoc loc = term->loc;
            IRValue ret64 = fn->next_value_id++;
            IRValue ret32 = fn->next_value_id++;
            opt_set_value_meta(fn, ret64, 8, 1, 0);
            opt_set_value_meta(fn, ret32, 4, 0, 0);
            IRInstArray out;
            out.data = xmalloc((fn->insts.len + 8) * sizeof(IRInst));
            out.len = 0;
            out.cap = fn->insts.len + 8;
            for (size_t ii = 0; ii < fn->insts.len; ii++) {
                if (ii == L->start) {
                    opt_push_inst(&out, fn->insts.data[ii]); /* label */
                    IRValue arg = base;
                    if (base_kind == 2) {
                        arg = fn->next_value_id++;
                        opt_set_value_meta(fn, arg, 8, 1, 0);
                        opt_push_inst(&out, opt_make_inst(IR_ADDR, arg, base, -1,
                                                           0, 8, 1, 0, loc));
                    }
                    if (base_off != 0) {
                        IRValue offv = fn->next_value_id++;
                        IRValue sum = fn->next_value_id++;
                        opt_set_value_meta(fn, offv, 8, 1, 0);
                        opt_set_value_meta(fn, sum, 8, 1, 0);
                        opt_push_inst(&out, opt_make_inst(IR_CONST, offv, -1, -1,
                                                           base_off, 8, 1, 0, loc));
                        opt_push_inst(&out, opt_make_inst(IR_ADD, sum, arg, offv,
                                                           0, 8, 1, 0, loc));
                        arg = sum;
                    }
                    IRInst call = opt_make_inst(IR_CALL, ret64, -1, -1, 0, 8, 1, 0, loc);
                    call.call_name = xstrdup("strlen");
                    call.call_nargs = 1;
                    call.call_args = xmalloc(sizeof(IRValue));
                    call.call_args[0] = arg;
                    call.call_callee = -1;
                    opt_push_inst(&out, call);
                    opt_push_inst(&out, opt_make_inst(IR_TRUNC, ret32, ret64, -1,
                                                       8, 4, 0, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi, ret32, -1,
                                                       0, 4, 0, 0, loc));
                    opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, exit_lbl,
                                                       0, 0, 0, loc));
                    ii = L->end - 1; /* skip the old body; for-loop increments */
                    continue;
                }
                opt_push_inst(&out, fn->insts.data[ii]);
            }
            free(fn->insts.data);
            fn->insts = out;
            hit = 1;
            changed = 1;
        }
        free(def_cnt);
        free(udef);
        free(is_const);
        free(cval);
        cfg_free(&cfg);
        if (!hit) break;
    }
    return changed;
}

/* Scalar SysV va_arg: the list is a local that never escapes, and every
 * fetch is a GP integer.  Replace va_start/va_arg with four scalar slots
 * so mem2reg keeps gp_offset and the reg-save pointer in registers.
 * Aggregates, floats, and escaped lists stay as the builtin. */
static int opt_lower_scalar_va(IRFunction *fn) {
    if (!g_opt_o2_mode || !fn || !fn->is_variadic || fn->insts.len == 0)
        return 0;
    if (target_current()->arch != TARGET_ARCH_X86_64
        || target_current()->os == TOS_WINDOWS)
        return 0;
    if (fn_has_nonlocal_cf(fn)) return 0;

    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    for (int i = 0; i < nv; i++) udef[i] = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op))
            udef[in->dst] = (int)i;
    }

    int alloca_v = -1, nstart = 0, narg = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op != IR_CALL || !in->call_name) continue;
        int kind = 0;
        if (strcmp(in->call_name, "va_start") == 0) kind = 1;
        else if (strcmp(in->call_name, "va_arg") == 0) kind = 2;
        else if (strcmp(in->call_name, "va_end") == 0) kind = 3;
        else continue;
        if (in->call_nargs < 1 || !in->call_args) { free(udef); return 0; }
        IRValue ap = in->call_args[0];
        if (ap < 0 || ap >= nv || udef[ap] < 0) { free(udef); return 0; }
        const IRInst *ad = &fn->insts.data[udef[ap]];
        if (ad->op != IR_ADDR || ad->a < 0) { free(udef); return 0; }
        if (alloca_v < 0) {
            alloca_v = ad->a;
        } else if (ad->a != alloca_v) {
            free(udef);
            return 0;
        }
        if (kind == 1) nstart++;
        if (kind == 2) {
            narg++;
            if (in->is_float || in->imm > 0 || in->dst < 0) {
                free(udef);
                return 0;
            }
            int w = in->width > 0 ? in->width : 4;
            if (w != 1 && w != 2 && w != 4 && w != 8) {
                free(udef);
                return 0;
            }
        }
    }
    if (nstart != 1 || narg < 1 || alloca_v < 0) { free(udef); return 0; }

    /* Every address of the list must be used only as the va_* pointer. */
    char *is_ap = xmalloc((size_t)nv);
    memset(is_ap, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ADDR && in->a == alloca_v && in->dst >= 0 && in->dst < nv)
            is_ap[in->dst] = 1;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst == alloca_v) continue;
        if (in->op == IR_ADDR && in->a == alloca_v) continue;
        if (in->a == alloca_v || in->b == alloca_v || in->dst == alloca_v) {
            free(is_ap); free(udef); return 0;
        }
        int va_call = in->op == IR_CALL && in->call_name
            && (strcmp(in->call_name, "va_start") == 0
                || strcmp(in->call_name, "va_arg") == 0
                || strcmp(in->call_name, "va_end") == 0);
        if (in->a >= 0 && in->a < nv && is_ap[in->a] && !va_call) {
            free(is_ap); free(udef); return 0;
        }
        if (in->op == IR_CALL && in->call_args) {
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av < 0 || av >= nv || !is_ap[av]) continue;
                if (!va_call || k != 0) { free(is_ap); free(udef); return 0; }
            }
        }
    }
    free(is_ap);
    free(udef);

    IRValue gp = fn->next_value_id++;
    IRValue fp = fn->next_value_id++;
    IRValue ov = fn->next_value_id++;
    IRValue rs = fn->next_value_id++;
    opt_set_value_meta(fn, gp, 4, 1, 0);
    opt_set_value_meta(fn, fp, 4, 1, 0);
    opt_set_value_meta(fn, ov, 8, 1, 0);
    opt_set_value_meta(fn, rs, 8, 1, 0);

    IRInstArray out;
    out.data = xmalloc((fn->insts.len + (size_t)narg * 24 + 16) * sizeof(IRInst));
    out.len = 0;
    out.cap = fn->insts.len + (size_t)narg * 24 + 16;

    SourceLoc zloc = fn->insts.data[0].loc;
    IRInst ag = opt_make_inst(IR_ALLOCA, gp, -1, -1, 0, 4, 1, 0, zloc);
    ag.alloca_bytes = 0;
    opt_push_inst(&out, ag);
    IRInst af = opt_make_inst(IR_ALLOCA, fp, -1, -1, 0, 4, 1, 0, zloc);
    af.alloca_bytes = 0;
    opt_push_inst(&out, af);
    IRInst ao = opt_make_inst(IR_ALLOCA, ov, -1, -1, 0, 8, 1, 0, zloc);
    ao.alloca_bytes = 0;
    opt_push_inst(&out, ao);
    IRInst ar = opt_make_inst(IR_ALLOCA, rs, -1, -1, 0, 8, 1, 0, zloc);
    ar.alloca_bytes = 0;
    opt_push_inst(&out, ar);

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if ((in->op == IR_ADDR && in->a == alloca_v)
            || (in->op == IR_ALLOCA && in->dst == alloca_v)) {
            opt_free_inst_aux(in);
            continue;
        }
        if (in->op == IR_CALL && in->call_name && strcmp(in->call_name, "va_end") == 0) {
            opt_free_inst_aux(in);
            continue;
        }
        if (in->op == IR_CALL && in->call_name && strcmp(in->call_name, "va_start") == 0) {
            SourceLoc loc = in->loc;
            IRValue g0 = fn->next_value_id++;
            IRValue f0 = fn->next_value_id++;
            IRValue o0 = fn->next_value_id++;
            IRValue r0 = fn->next_value_id++;
            opt_set_value_meta(fn, g0, 4, 1, 0);
            opt_set_value_meta(fn, f0, 4, 1, 0);
            opt_set_value_meta(fn, o0, 8, 1, 0);
            opt_set_value_meta(fn, r0, 8, 1, 0);
            IRInst c;
            c = opt_make_inst(IR_CALL, g0, -1, -1, 0, 4, 1, 0, loc);
            c.call_name = xstrdup("__fcc_va_gp_base");
            opt_push_inst(&out, c);
            c = opt_make_inst(IR_CALL, f0, -1, -1, 0, 4, 1, 0, loc);
            c.call_name = xstrdup("__fcc_va_fp_base");
            opt_push_inst(&out, c);
            c = opt_make_inst(IR_CALL, o0, -1, -1, 0, 8, 1, 0, loc);
            c.call_name = xstrdup("__fcc_va_ov_ptr");
            opt_push_inst(&out, c);
            c = opt_make_inst(IR_CALL, r0, -1, -1, 0, 8, 1, 0, loc);
            c.call_name = xstrdup("__fcc_va_rs_ptr");
            opt_push_inst(&out, c);
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, gp, g0, 0, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, fp, f0, 0, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, ov, o0, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, rs, r0, 0, 8, 1, 0, loc));
            opt_free_inst_aux(in);
            continue;
        }
        if (in->op == IR_CALL && in->call_name && strcmp(in->call_name, "va_arg") == 0) {
            SourceLoc loc = in->loc;
            int w = in->width > 0 ? in->width : 4;
            int uns = in->is_unsigned;
            IRValue dst = in->dst;
            int Lreg = fn->next_label_id++;
            int Lov = fn->next_label_id++;
            int Ljoin = fn->next_label_id++;
            IRValue gpv = fn->next_value_id++;
            IRValue c48 = fn->next_value_id++;
            IRValue ge = fn->next_value_id++;
            IRValue rsv = fn->next_value_id++;
            IRValue gz = fn->next_value_id++;
            IRValue ptr = fn->next_value_id++;
            IRValue valr = fn->next_value_id++;
            IRValue c8 = fn->next_value_id++;
            IRValue gp2 = fn->next_value_id++;
            IRValue ovv = fn->next_value_id++;
            IRValue valo = fn->next_value_id++;
            IRValue c8w = fn->next_value_id++;
            IRValue ov2 = fn->next_value_id++;
            IRValue vr = fn->next_value_id++;
            IRValue vo = fn->next_value_id++;
            opt_set_value_meta(fn, gpv, 4, 1, 0);
            opt_set_value_meta(fn, c48, 4, 1, 0);
            opt_set_value_meta(fn, ge, 4, 1, 0);
            opt_set_value_meta(fn, rsv, 8, 1, 0);
            opt_set_value_meta(fn, gz, 8, 1, 0);
            opt_set_value_meta(fn, ptr, 8, 1, 0);
            opt_set_value_meta(fn, valr, 8, 1, 0);
            opt_set_value_meta(fn, c8, 4, 1, 0);
            opt_set_value_meta(fn, gp2, 4, 1, 0);
            opt_set_value_meta(fn, ovv, 8, 1, 0);
            opt_set_value_meta(fn, valo, 8, 1, 0);
            opt_set_value_meta(fn, c8w, 8, 1, 0);
            opt_set_value_meta(fn, ov2, 8, 1, 0);
            opt_set_value_meta(fn, vr, w, uns, 0);
            opt_set_value_meta(fn, vo, w, uns, 0);
            opt_set_value_meta(fn, dst, w, uns, 0);
            opt_push_inst(&out, opt_make_inst(IR_LOAD, gpv, gp, -1, 0, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CONST, c48, -1, -1, 48, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CONST, c8, -1, -1, 8, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_GE, ge, gpv, c48, 0, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CBR, -1, ge, Lreg, Lov, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, Lreg, 0, 0, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LOAD, rsv, rs, -1, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_ZEXT, gz, gpv, -1, 4, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_ADD, ptr, rsv, gz, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, valr, ptr, -1, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_ADD, gp2, gpv, c8, 0, 4, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, gp, gp2, 0, 4, 1, 0, loc));
            if (w == 8)
                opt_push_inst(&out, opt_make_inst(IR_COPY, vr, valr, -1, 0, 8, uns, 0, loc));
            else
                opt_push_inst(&out, opt_make_inst(IR_TRUNC, vr, valr, -1, 8, w, uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_COPY, dst, vr, -1, 0, w, uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, Ljoin, 0, 0, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, Lov, 0, 0, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LOAD, ovv, ov, -1, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LOAD_PTR, valo, ovv, -1, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_CONST, c8w, -1, -1, 8, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_ADD, ov2, ovv, c8w, 0, 8, 1, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_STORE, -1, ov, ov2, 0, 8, 1, 0, loc));
            if (w == 8)
                opt_push_inst(&out, opt_make_inst(IR_COPY, vo, valo, -1, 0, 8, uns, 0, loc));
            else
                opt_push_inst(&out, opt_make_inst(IR_TRUNC, vo, valo, -1, 8, w, uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_COPY, dst, vo, -1, 0, w, uns, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_BR, -1, -1, -1, Ljoin, 0, 0, 0, loc));
            opt_push_inst(&out, opt_make_inst(IR_LABEL, -1, -1, -1, Ljoin, 0, 0, 0, loc));
            opt_free_inst_aux(in);
            continue;
        }
        opt_push_inst_p(&out, in);
    }
    free(fn->insts.data);
    fn->insts = out;
    return 1;
}

/* A run of byte-equality tests against constants (a string compare unrolled
 * one byte at a time) becomes one wider equality.  Each block is
 * label / address add / byte load / sign-extend / compare / branch. */
static int block_is_byte_eq(const IRFunction *fn, const CFG *cfg, int b,
                             const int *udef, const char *is_const, const int64_t *cval,
                             const int *use_count,
                             int *off_out, int *base_out, int *idx_out,
                             int *load_out, int *cmp_out, int *cbr_out,
                             int *eq_lab, int *ne_lab, int *byte_out) {
    if (b < 0 || (size_t)b >= cfg->num) return 0;
    size_t end = cfg->blocks[b].end, start = cfg->blocks[b].start;
    int load_i = -1, cmp_i = -1, cbr_i = -1;
    for (size_t i = start; i < end; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_CONST || in->op == IR_COPY ||
            in->op == IR_ADD || in->op == IR_SUB || in->op == IR_SEXT ||
            in->op == IR_ZEXT)
            continue;
        if (in->op == IR_LOAD_PTR && in->width == 1 && !in->is_volatile && load_i < 0) {
            load_i = (int)i;
            continue;
        }
        if ((in->op == IR_EQ || in->op == IR_NE) && in->width <= 4 && cmp_i < 0) {
            cmp_i = (int)i;
            continue;
        }
        if (in->op == IR_CBR && cbr_i < 0) { cbr_i = (int)i; continue; }
        return 0;
    }
    if (load_i < 0 || cmp_i < 0 || cbr_i != (int)end - 1) return 0;
    const IRInst *ld = &fn->insts.data[load_i];
    const IRInst *cmp = &fn->insts.data[cmp_i];
    const IRInst *cbr = &fn->insts.data[cbr_i];
    if (cbr->a != cmp->dst) return 0;
    int mem = -1, cst = -1;
    if (is_const[cmp->a]) { cst = cmp->a; mem = cmp->b; }
    else if (is_const[cmp->b]) { cst = cmp->b; mem = cmp->a; }
    else return 0;
    if (mem < 0 || cval[cst] < 0 || cval[cst] > 127 || use_count[cst] != 1) return 0;
    int ext = (udef[mem] >= 0 && udef[mem] > load_i) ? udef[mem] : -1;
    if (ext >= 0) {
        const IRInst *ex = &fn->insts.data[ext];
        if ((ex->op == IR_SEXT || ex->op == IR_ZEXT || ex->op == IR_COPY) && ex->a == ld->dst)
            mem = ld->dst;
        else return 0;
    } else if (mem != ld->dst) return 0;
    MemKey k;
    mem_decompose_ptr(fn, udef, is_const, cval, ld->a, &k);
    if (k.base_v < 0 || k.idx_v >= 0 || cmp->a < 0 || cmp->b < 0) return 0;
    int eq = cmp->op == IR_EQ ? (int)cbr->imm : cbr->b;
    int ne = cmp->op == IR_EQ ? cbr->b : (int)cbr->imm;
    int ne_blk = cfg_find_label(cfg, ne);
    if (ne_blk >= 0 && cfg->blocks[ne_blk].num_preds == 1) {
        int j = -1;
        for (size_t i = cfg->blocks[ne_blk].start; i < cfg->blocks[ne_blk].end; i++) {
            IROpcode op = fn->insts.data[i].op;
            if (op == IR_LABEL) continue;
            if (op == IR_BR && j < 0) { j = fn->insts.data[i].imm; continue; }
            j = -2;
        }
        if (j >= 0) ne = j;
    }
    *off_out = (int)k.off; *base_out = k.base_v; *idx_out = k.idx_v;
    *load_out = load_i; *cmp_out = cmp_i; *cbr_out = cbr_i;
    *eq_lab = eq; *ne_lab = ne; *byte_out = (int)cval[cst];
    return 1;
}

static int opt_pack_byte_cmps(IRFunction *fn) {
    if (fn_has_nonlocal_cf(fn)) return 0;
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    int *use_count = xmalloc((size_t)nv * sizeof(int));
    memset(use_count, 0, (size_t)nv * sizeof(int));
    for (int i = 0; i < nv; i++) { udef[i] = -1; is_const[i] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op) && udef[in->dst] < 0)
            udef[in->dst] = (int)i;
        if (in->op == IR_CONST && in->dst >= 0 && in->dst < nv && !in->is_float) {
            is_const[in->dst] = 1; cval[in->dst] = in->imm;
        }
        int ops[4] = { in->a, in->b, in->c, -1 };
        for (int k = 0; k < 3; k++)
            if (ops[k] >= 0 && ops[k] < nv) use_count[ops[k]]++;
        for (int k = 0; k < in->call_nargs; k++)
            if (in->call_args[k] >= 0 && in->call_args[k] < nv) use_count[in->call_args[k]]++;
    }
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    int *chain_b = xmalloc(8 * sizeof(int));
    int *chain_load = xmalloc(8 * sizeof(int));
    int *chain_cmp = xmalloc(8 * sizeof(int));
    int *chain_byte = xmalloc(8 * sizeof(int));
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        int off, base, idx, load, cmp, cbr, eq, ne, byte;
        if (!block_is_byte_eq(fn, &cfg, (int)bi, udef, is_const, cval, use_count,
                              &off, &base, &idx, &load, &cmp, &cbr, &eq, &ne, &byte))
            continue;
        int n = 0;
        int cur = (int)bi, cur_off = off, cur_eq = eq, cur_ne = ne, cur_base = base;
        while (n < 4 && cur >= 0) {
            int o2, b2, i2, l2, c2, br2, e2, n2, by2;
            if (!block_is_byte_eq(fn, &cfg, cur, udef, is_const, cval, use_count,
                                  &o2, &b2, &i2, &l2, &c2, &br2, &e2, &n2, &by2))
                break;
            if (b2 != cur_base || i2 >= 0 || o2 != cur_off || n2 != cur_ne) break;
            chain_b[n] = cur; chain_load[n] = l2; chain_cmp[n] = c2; chain_byte[n] = by2;
            n++;
            cur = cfg_find_label(&cfg, e2);
            cur_off = o2 + 1;
            cur_eq = e2;
            cur_ne = n2;
            if (n == 2 || n == 4) {
                int longer = 0;
                if (n < 4 && cur >= 0) {
                    int o3, b3, i3, l3, c3, br3, e3, n3, by3;
                    longer = block_is_byte_eq(fn, &cfg, cur, udef, is_const, cval, use_count,
                                              &o3, &b3, &i3, &l3, &c3, &br3, &e3, &n3, &by3) &&
                             b3 == cur_base && o3 == cur_off && n3 == cur_ne;
                }
                if (longer) continue;
                uint64_t packed = 0;
                for (int k = 0; k < n; k++) packed |= (uint64_t)(chain_byte[k] & 0xff) << (8 * k);
                IRInst *ld0 = &fn->insts.data[chain_load[0]];
                IRInst *cmp0 = &fn->insts.data[chain_cmp[0]];
                IRInst *br0 = &fn->insts.data[cfg.blocks[chain_b[0]].end - 1];
                int cst = is_const[cmp0->a] ? cmp0->a : cmp0->b;
                int cdef = udef[cst];
                if (cdef < 0) break;
                fn->insts.data[cdef].imm = (int64_t)packed;
                fn->insts.data[cdef].width = n;
                ld0->width = n;
                cmp0->op = IR_EQ;
                cmp0->width = n;
                cmp0->a = ld0->dst;
                cmp0->b = cst;
                br0->a = cmp0->dst;
                br0->imm = cur_eq;
                br0->b = cur_ne;
                for (int k = 1; k < n; k++) {
                    IRInst *br = &fn->insts.data[cfg.blocks[chain_b[k]].end - 1];
                    br->op = IR_BR;
                    br->a = br->b = -1;
                    br->imm = cur_eq;
                }
                changed = 1;
                break;
            }
        }
    }
    free(chain_b); free(chain_load); free(chain_cmp); free(chain_byte);
    cfg_free(&cfg);
    free(udef); free(is_const); free(cval); free(use_count);
    return changed;
}

/* Two jump tables on the same index (set then get of one key).  A case
 * arm that only rejoins the second dispatch already knows its slot, so
 * branch straight to that arm. */
static int opt_correlate_switch(IRFunction *fn) {
    if (!g_opt_o2_mode || !fn || fn->insts.len == 0 || fn_has_nonlocal_cf(fn))
        return 0;
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    for (int i = 0; i < nv; i++) { udef[i] = -1; is_const[i] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op)) {
            if (udef[in->dst] < 0) udef[in->dst] = (int)i;
            else udef[in->dst] = -2;
        }
        if (in->op == IR_CONST && !in->is_float && in->dst >= 0 && in->dst < nv
            && udef[in->dst] >= 0) {
            is_const[in->dst] = 1;
            cval[in->dst] = in->imm;
        }
    }
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len && !changed; i++) {
        const IRInst *t1 = &fn->insts.data[i];
        if (t1->op != IR_BR_TABLE || !t1->call_args || t1->call_nargs < 2) continue;
        for (size_t j = i + 1; j < fn->insts.len && !changed; j++) {
            const IRInst *t2 = &fn->insts.data[j];
            if (t2->op != IR_BR_TABLE || !t2->call_args) continue;
            if (t2->call_nargs != t1->call_nargs) continue;
            if (t1->a < 0 || t2->a < 0 || t1->a >= nv || t2->a >= nv) continue;
            int same = (t1->a == t2->a);
            if (!same && udef[t1->a] >= 0 && udef[t2->a] >= 0) {
                const IRInst *d1 = &fn->insts.data[udef[t1->a]];
                const IRInst *d2 = &fn->insts.data[udef[t2->a]];
                IRValue pa = d1->a, pb = d2->a;
                for (int hop = 0; hop < 4; hop++) {
                    if (pa < 0 || pa >= nv || udef[pa] < 0) break;
                    const IRInst *c = &fn->insts.data[udef[pa]];
                    if (c->op != IR_COPY) break;
                    pa = c->a;
                }
                for (int hop = 0; hop < 4; hop++) {
                    if (pb < 0 || pb >= nv || udef[pb] < 0) break;
                    const IRInst *c = &fn->insts.data[udef[pb]];
                    if (c->op != IR_COPY) break;
                    pb = c->a;
                }
                int asame = (pa == pb);
                if (!asame && pa >= 0 && pb >= 0 && udef[pa] >= 0 && udef[pb] >= 0) {
                    const IRInst *la = &fn->insts.data[udef[pa]];
                    const IRInst *lb = &fn->insts.data[udef[pb]];
                    if (la->op == IR_LOAD_PTR && lb->op == IR_LOAD_PTR && la->a == lb->a
                        && la->width == lb->width)
                        asame = 1;
                }
                if (d1->op == d2->op && (d1->op == IR_SUB || d1->op == IR_ADD)
                    && d1->width == d2->width && d1->is_unsigned == d2->is_unsigned
                    && asame) {
                    int bsame = d1->b == d2->b;
                    if (!bsame && d1->b >= 0 && d2->b >= 0 && d1->b < nv && d2->b < nv
                        && is_const[d1->b] && is_const[d2->b]
                        && cval[d1->b] == cval[d2->b])
                        bsame = 1;
                    if (!bsame && d1->b >= 0 && d2->b >= 0 && udef[d1->b] >= 0 && udef[d2->b] >= 0) {
                        const IRInst *cb1 = &fn->insts.data[udef[d1->b]];
                        const IRInst *cb2 = &fn->insts.data[udef[d2->b]];
                        if (cb1->op == IR_CONST && cb2->op == IR_CONST && cb1->imm == cb2->imm)
                            bsame = 1;
                    }
                    same = bsame;
                }
            }
            if (!same) continue;
            int t2b = -1;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (j >= cfg.blocks[bi].start && j < cfg.blocks[bi].end) {
                    t2b = (int)bi;
                    break;
                }
            }
            if (t2b < 0) continue;
            int t1b = -1;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (i >= cfg.blocks[bi].start && i < cfg.blocks[bi].end) {
                    t1b = (int)bi;
                    break;
                }
            }
            if (t1b < 0) continue;
            for (int k = 0; k < t1->call_nargs; k++) {
                int cb = cfg_find_label(&cfg, t1->call_args[k]);
                if (cb < 0 || cfg.blocks[cb].num_preds != 1) continue;
                if (cfg.blocks[cb].preds[0] != t1b) continue;
                if (cfg.blocks[cb].end <= cfg.blocks[cb].start) continue;
                IRInst *term = &fn->insts.data[cfg.blocks[cb].end - 1];
                if (term->op != IR_BR) continue;
                int dest = cfg_find_label(&cfg, (int)term->imm);
                if (dest < 0) continue;
                /* The arm rejoins the second switch, possibly via the
                 * bounds check sitting just in front of it. */
                int reaches = (dest == t2b);
                if (!reaches) {
                    int q[16];
                    int qn = 0;
                    q[qn++] = dest;
                    char *seen = xmalloc(cfg.num);
                    memset(seen, 0, cfg.num);
                    seen[dest] = 1;
                    for (int qi = 0; qi < qn && !reaches && qi < 8; qi++) {
                        int b = q[qi];
                        for (size_t si = 0; si < cfg.blocks[b].num_succs; si++) {
                            int s = cfg.blocks[b].succs[si];
                            if (s == t2b) { reaches = 1; break; }
                            if (s < 0 || (size_t)s >= cfg.num || seen[s] || qn >= 16) continue;
                            seen[s] = 1;
                            q[qn++] = s;
                        }
                    }
                    free(seen);
                }
                if (!reaches) continue;
                term->imm = t2->call_args[k];
                changed = 1;
            }
        }
    }
    free(udef);
    free(is_const);
    free(cval);
    cfg_free(&cfg);
    return changed;
}

/* A chain of `if (size == K) ...` tests on the same integer.  When the
 * first test fails, later tests of that same K fail too, so the fail edge
 * jumps to the next different K. */
static int block_is_size_eq(const IRFunction *fn, const CFG *cfg, int b,
                             const int *udef, const char *is_const, const int64_t *cval,
                             int *sz_out, int *base_out, int *cbr_out,
                             int *match_lab, int *fail_lab) {
    if (b < 0 || (size_t)b >= cfg->num) return 0;
    size_t end = cfg->blocks[b].end, start = cfg->blocks[b].start;
    int load_i = -1, cmp_i = -1, cbr_i = -1;
    for (size_t i = start; i < end; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_CONST || in->op == IR_COPY ||
            in->op == IR_ADD || in->op == IR_SUB)
            continue;
        if (in->op == IR_LOAD_PTR && in->width == 4 && !in->is_volatile && load_i < 0) {
            load_i = (int)i;
            continue;
        }
        if ((in->op == IR_EQ || in->op == IR_NE) && cmp_i < 0) {
            cmp_i = (int)i;
            continue;
        }
        if (in->op == IR_CBR && cbr_i < 0) { cbr_i = (int)i; continue; }
        return 0;
    }
    if (load_i < 0 || cmp_i < 0 || cbr_i != (int)end - 1) return 0;
    const IRInst *ld = &fn->insts.data[load_i];
    const IRInst *cmp = &fn->insts.data[cmp_i];
    const IRInst *cbr = &fn->insts.data[cbr_i];
    if (cbr->a != cmp->dst) return 0;
    int mem = -1, cst = -1;
    if (cmp->a >= 0 && is_const[cmp->a]) { cst = cmp->a; mem = cmp->b; }
    else if (cmp->b >= 0 && is_const[cmp->b]) { cst = cmp->b; mem = cmp->a; }
    else return 0;
    if (mem != ld->dst) return 0;
    if (cval[cst] < 1 || cval[cst] > 64) return 0;
    MemKey k;
    mem_decompose_ptr(fn, udef, is_const, cval, ld->a, &k);
    if (k.base_v < 0 || k.idx_v >= 0 || k.off != 0) return 0;
    int match = cmp->op == IR_EQ ? (int)cbr->imm : cbr->b;
    int fail = cmp->op == IR_EQ ? cbr->b : (int)cbr->imm;
    *sz_out = (int)cval[cst];
    *base_out = k.base_v;
    *cbr_out = cbr_i;
    *match_lab = match;
    *fail_lab = fail;
    return 1;
}

static int opt_skip_same_size(IRFunction *fn) {
    if (fn_has_nonlocal_cf(fn)) return 0;
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    for (int i = 0; i < nv; i++) { udef[i] = -1; is_const[i] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv && !opt_op_vec_store(in->op) && udef[in->dst] < 0)
            udef[in->dst] = (int)i;
        if (in->op == IR_CONST && in->dst >= 0 && in->dst < nv && !in->is_float) {
            is_const[in->dst] = 1; cval[in->dst] = in->imm;
        }
    }
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    char *seen = xmalloc(cfg.num ? cfg.num : 1);
    memset(seen, 0, cfg.num ? cfg.num : 1);
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        if (seen[bi]) continue;
        int sz, base, cbr, match, fail;
        if (!block_is_size_eq(fn, &cfg, (int)bi, udef, is_const, cval,
                              &sz, &base, &cbr, &match, &fail))
            continue;
        int blk[16], szs[16], cbrs[16], fails[16], matches[16];
        int n = 0;
        int cur = (int)bi;
        while (n < 16 && cur >= 0 && (size_t)cur < cfg.num && !seen[cur]) {
            int sz2, base2, cbr2, match2, fail2;
            if (!block_is_size_eq(fn, &cfg, cur, udef, is_const, cval,
                                  &sz2, &base2, &cbr2, &match2, &fail2))
                break;
            if (base2 != base) break;
            blk[n] = cur; szs[n] = sz2; cbrs[n] = cbr2;
            fails[n] = fail2; matches[n] = match2;
            seen[cur] = 1;
            n++;
            cur = cfg_find_label(&cfg, fail2);
        }
        if (n < 2) continue;
        for (int i = 0; i < n; i++) {
            int j = i + 1;
            while (j < n && szs[j] == szs[i]) j++;
            if (j < n && j != i + 1) {
                int dest = cfg.blocks[blk[j]].label;
                if (dest >= 0 && dest != fails[i]) {
                    IRInst *br = &fn->insts.data[cbrs[i]];
                    if (br->op == IR_CBR) {
                        if (br->b == fails[i]) { br->b = dest; changed = 1; }
                        else if ((int)br->imm == fails[i]) { br->imm = dest; changed = 1; }
                    }
                }
            }
            /* Size already matched, so the next key of this size does not
             * need its own size test.  Point the payload's fail edge at
             * that key's payload. */
            if (i + 1 < n && szs[i + 1] == szs[i]) {
                int pb = cfg_find_label(&cfg, matches[i]);
                if (pb < 0) continue;
                IRInst *pbr = &fn->insts.data[cfg.blocks[pb].end - 1];
                if (pbr->op != IR_CBR) continue;
                int dest = matches[i + 1];
                if (dest < 0 || dest == fails[i]) continue;
                if (pbr->b == fails[i]) { pbr->b = dest; changed = 1; }
                else if ((int)pbr->imm == fails[i]) { pbr->imm = dest; changed = 1; }
            }
        }
    }
    free(seen);
    cfg_free(&cfg);
    free(udef); free(is_const); free(cval);
    return changed;
}

/* Pull `x & mask` and its compare-to-zero next to the branch that uses
 * them, so codegen can emit `test $mask, %reg` instead of a copy and an and. */
static int opt_sched_mask_test(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    int *uses = xmalloc((size_t)nv * sizeof(int));
    for (int i = 0; i < nv; i++) { udef[i] = -1; uses[i] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv) {
            if (udef[in->dst] < 0) udef[in->dst] = (int)i;
            else udef[in->dst] = -2;
        }
        int ops[3] = { in->a, in->b, in->c };
        for (int k = 0; k < 3; k++)
            if (ops[k] >= 0 && ops[k] < nv) uses[ops[k]]++;
        if (in->op == IR_CALL) {
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] >= 0 && in->call_args[k] < nv)
                    uses[in->call_args[k]]++;
        }
    }
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num; bi++) {
        size_t start = cfg.blocks[bi].start, end = cfg.blocks[bi].end;
        if (end <= start) continue;
        size_t cbr_i = end - 1;
        const IRInst *cbr = &fn->insts.data[cbr_i];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
        int cond_i = udef[cbr->a];
        if (cond_i < (int)start || cond_i >= (int)cbr_i) continue;
        const IRInst *cond = &fn->insts.data[cond_i];
        int cmp_i = -1, band_i = -1;
        if ((cond->op == IR_EQ || cond->op == IR_NE) && uses[cond->dst] == 1) {
            int zero = 0;
            if (cond->b >= 0 && cond->b < nv && udef[cond->b] >= 0 &&
                fn->insts.data[udef[cond->b]].op == IR_CONST &&
                fn->insts.data[udef[cond->b]].imm == 0)
                zero = 1;
            if (!zero) continue;
            cmp_i = cond_i;
            if (cond->a < 0 || cond->a >= nv || uses[cond->a] != 1) continue;
            band_i = udef[cond->a];
        } else if (cond->op == IR_BAND && uses[cond->dst] == 1) {
            band_i = cond_i;
        } else continue;
        if (band_i < (int)start || band_i >= (int)cbr_i) continue;
        const IRInst *band = &fn->insts.data[band_i];
        if (band->op != IR_BAND || band->is_float) continue;
        if (band->width != 4 && band->width != 8) continue;
        int mask = -1, src = -1;
        if (band->b >= 0 && band->b < nv && udef[band->b] >= 0 &&
            fn->insts.data[udef[band->b]].op == IR_CONST) {
            mask = band->b; src = band->a;
        } else if (band->a >= 0 && band->a < nv && udef[band->a] >= 0 &&
                   fn->insts.data[udef[band->a]].op == IR_CONST) {
            mask = band->a; src = band->b;
        }
        if (mask < 0 || src < 0) continue;
        int blocked = 0;
        for (int k = band_i + 1; k < (int)cbr_i; k++) {
            if (k == cmp_i) continue;
            const IRInst *in = &fn->insts.data[k];
            if (in->dst == src || in->dst == mask) { blocked = 1; break; }
        }
        if (blocked) continue;
        if (band_i + 1 == cmp_i && (size_t)cmp_i + 1 == cbr_i) continue;
        if (cmp_i < 0 && (size_t)band_i + 1 == cbr_i) continue;
        IRInst sb = *band;
        IRInst sc;
        int has_cmp = cmp_i >= 0;
        if (has_cmp) sc = fn->insts.data[cmp_i];
        size_t n = end - start;
        IRInst *tmp = xmalloc(n * sizeof(IRInst));
        size_t w = 0;
        for (size_t k = start; k < cbr_i; k++) {
            if ((int)k == band_i || (int)k == cmp_i) continue;
            tmp[w++] = fn->insts.data[k];
        }
        tmp[w++] = sb;
        if (has_cmp) tmp[w++] = sc;
        tmp[w++] = fn->insts.data[cbr_i];
        if (w != n) { free(tmp); continue; }
        memcpy(&fn->insts.data[start], tmp, n * sizeof(IRInst));
        free(tmp);
        changed = 1;
        break;
    }
    cfg_free(&cfg);
    free(udef);
    free(uses);
    return changed;
}

/* ================================================================== */
/* gcc -O1 alignment: CCP, forwprop, sink, phiopt, move-loop-stores   */
/* Algorithms key only on IR / CFG shape (no case or symbol names).   */
/* ================================================================== */

static int o1_inst_is_pure_arith(IROpcode op) {
    switch (op) {
    case IR_ADD: case IR_SUB: case IR_MUL:
    case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_ROL:
    case IR_NEG: case IR_BNOT:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_BITCAST:
        return 1;
    default:
        return 0;
    }
}

static int o1_replace_use_val(IRInst *in, IRValue from, IRValue to) {
    int ch = 0;
    if (in->op == IR_LABEL || in->op == IR_BR) return 0;
    if (in->op == IR_DBG_VALUE) {
        if (in->a == from) { in->a = to; return 1; }
        return 0;
    }
    if (in->op != IR_ADDR && in->a == from) { in->a = to; ch = 1; }
    if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
        && in->b == from) {
        in->b = to;
        ch = 1;
    }
    if (opt_op_vec_store(in->op) && in->dst == from) {
        in->dst = to;
        ch = 1;
    }
    if (in->op == IR_RETURN || in->op == IR_SELECT) {
        if (in->c == from) { in->c = to; ch = 1; }
        if (in->op == IR_RETURN && in->d == from) { in->d = to; ch = 1; }
    }
    if (in->op == IR_CALL || in->op == IR_ASM) {
        if (in->op == IR_CALL && in->call_callee == from) {
            in->call_callee = to;
            ch = 1;
        }
        for (int k = 0; k < in->call_nargs; k++) {
            if (in->call_args[k] == from) {
                in->call_args[k] = to;
                ch = 1;
            }
        }
    }
    return ch;
}

/* Insert IR_CONST at `insert_at`; return new SSA dst. */
static IRValue o1_insert_const(IRFunction *fn, int64_t imm, int width,
                               int is_unsigned, SourceLoc loc, size_t insert_at) {
    IRValue v = fn->next_value_id++;
    opt_set_value_meta(fn, v, width, is_unsigned, 0);
    IRInst c = opt_make_inst(IR_CONST, v, -1, -1, imm, width, is_unsigned, 0, loc);
    if (fn->insts.len + 1 > fn->insts.cap) {
        size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
        while (ncap < fn->insts.len + 1) ncap *= 2;
        fn->insts.cap = ncap;
        fn->insts.data = xrealloc(fn->insts.data, ncap * sizeof(IRInst));
    }
    if (insert_at > fn->insts.len) insert_at = fn->insts.len;
    memmove(&fn->insts.data[insert_at + 1], &fn->insts.data[insert_at],
            (fn->insts.len - insert_at) * sizeof(IRInst));
    fn->insts.data[insert_at] = c;
    fn->insts.len++;
    return v;
}

/* Conditional constant / equality propagation (gcc -ftree-ccp).
 * From `c = (x == K); CBR c, T, F`, rewrite uses of x to K in the
 * equality successor when that block has a single predecessor. */
static int opt_ccp(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t bi = 0; bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *term = &fn->insts.data[blk->end - 1];
        if (term->op != IR_CBR || term->a < 0 || term->a >= nv) continue;
        int cmp_i = udef[term->a];
        if (cmp_i < 0) continue;
        const IRInst *cmp = &fn->insts.data[cmp_i];
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;

        IRValue x = -1;
        int64_t k = 0;
        if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a]
            && cmp->b >= 0 && cmp->b < nv && def_cnt[cmp->b] == 1) {
            x = cmp->b;
            k = cval[cmp->a];
        } else if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b]
                   && cmp->a >= 0 && cmp->a < nv && def_cnt[cmp->a] == 1) {
            x = cmp->a;
            k = cval[cmp->b];
        } else {
            continue;
        }

        int tblk = cfg_find_label(&cfg, (int)term->imm);
        int fblk = cfg_find_label(&cfg, term->b);
        if (tblk < 0 || fblk < 0) continue;
        int eq_blk = (cmp->op == IR_EQ) ? tblk : fblk;
        if (cfg.blocks[eq_blk].num_preds != 1) continue;

        const CFGBlock *eb = &cfg.blocks[eq_blk];
        /* Any use of x in eq block? */
        int any = 0;
        for (size_t i = eb->start; i < eb->end; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst == x) continue;
            if (in->op != IR_LABEL && in->op != IR_BR && in->op != IR_ADDR && in->a == x)
                any = 1;
            else if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == x)
                any = 1;
            else if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == x)
                any = 1;
            else if (in->op == IR_RETURN && in->d == x)
                any = 1;
            if (any) break;
        }
        if (!any) continue;

        size_t ins = eb->start;
        if (ins < fn->insts.len && fn->insts.data[ins].op == IR_LABEL) ins++;
        int w = opt_val_width(fn, x);
        int u = opt_val_unsigned(fn, x);
        IRValue cdst = o1_insert_const(fn, k, w, u, fn->loc, ins);
        /* Block range shifted by +1 after insert. */
        size_t end = eb->end + 1;
        if (end > fn->insts.len) end = fn->insts.len;
        for (size_t i = ins + 1; i < end; i++) {
            if (o1_replace_use_val(&fn->insts.data[i], x, cdst))
                changed = 1;
        }
        break; /* one rewrite per call; caller iterates */
    }

    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}

/* Forward prop (gcc -ftree-forwprop / -fforward-propagate).
 * Safe (x±c1)±c2 folding: always insert a FRESH CONST before the outer
 * op; never mutate or reuse a later CONST (avoids use-before-def and
 * shared-imm bugs). Also COPY-of-COPY and trunc(ext) identity. */
static int opt_forwprop(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t ui = 0; ui < fn->insts.len; ui++) {
        IRInst *u = &fn->insts.data[ui];
        if (u->op == IR_LABEL || u->op == IR_BR) continue;
        if (u->op != IR_ADDR && u->a >= 0 && u->a < nv) use_cnt[u->a]++;
        if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
            && u->b >= 0 && u->b < nv) use_cnt[u->b]++;
        if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c >= 0 && u->c < nv)
            use_cnt[u->c]++;
        if (u->op == IR_CALL || u->op == IR_ASM) {
            if (u->call_callee >= 0 && u->call_callee < nv) use_cnt[u->call_callee]++;
            for (int k = 0; k < u->call_nargs; k++)
                if (u->call_args[k] >= 0 && u->call_args[k] < nv)
                    use_cnt[u->call_args[k]]++;
        }
    }
    int changed = 0;

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->is_float) continue;

        /* (x ± c1) ± c2  with unique-def inner, single use of inner, const RHS. */
        if ((in->op == IR_ADD || in->op == IR_SUB)
            && in->a >= 0 && in->a < nv && def_cnt[in->a] == 1
            && use_cnt[in->a] == 1
            && in->b >= 0 && in->b < nv && is_const[in->b]
            && udef[in->a] >= 0 && (size_t)udef[in->a] < i) {
            const IRInst *inner = &fn->insts.data[udef[in->a]];
            if ((inner->op == IR_ADD || inner->op == IR_SUB)
                && !inner->is_float
                && inner->b >= 0 && inner->b < nv && is_const[inner->b]
                && inner->width == in->width
                && inner->is_unsigned == in->is_unsigned
                && inner->a >= 0 && inner->a < nv) {
                int64_t c1 = cval[inner->b];
                int64_t c2 = cval[in->b];
                int64_t left = (inner->op == IR_ADD) ? c1 : -c1;
                int64_t right = (in->op == IR_ADD) ? c2 : -c2;
                int64_t comb = left + right;
                int w = in->width ? in->width : 4;
                /* Truncate to operand width (two's complement wrap). */
                if (w == 4) comb = (int64_t)(int32_t)comb;
                else if (w == 2) comb = (int64_t)(int16_t)comb;
                else if (w == 1) comb = (int64_t)(int8_t)comb;
                if (comb == 0) {
                    in->op = IR_COPY;
                    in->a = inner->a;
                    in->b = -1;
                    in->imm = 0;
                    changed = 1;
                    continue;
                }
                int64_t abs_c = comb < 0 ? -comb : comb;
                /* Always insert a fresh CONST immediately before the op.
                 * Reusing an earlier CONST by linear index is unsafe: it may
                 * sit in a sibling CFG block and not dominate this use. */
                IRValue xbase = inner->a;
                int ou = in->is_unsigned;
                int ow = in->width;
                SourceLoc loc = in->loc;
                IROpcode nop = (comb >= 0) ? IR_ADD : IR_SUB;
                IRValue kc = o1_insert_const(fn, abs_c, ow, ou, loc, i);
                in = &fn->insts.data[i + 1];
                in->op = nop;
                in->a = xbase;
                in->b = kc;
                free(def_cnt); free(udef); free(is_const); free(cval); free(use_cnt);
                return 1;
            }
        }

        if (in->op == IR_COPY && in->a >= 0 && in->a < nv && def_cnt[in->a] == 1
            && udef[in->a] >= 0) {
            const IRInst *inner = &fn->insts.data[udef[in->a]];
            if (inner->op == IR_COPY && inner->a >= 0 && inner->a != in->dst
                && def_cnt[inner->a] == 1) {
                in->a = inner->a;
                changed = 1;
            }
            continue;
        }

        /* Same-width TRUNC is a signedness retag ((int)u32 / (unsigned)i32):
         * bits unchanged.  Lower to COPY so RA copy-affinity can coalesce
         * away the mov that codegen would otherwise emit (gcc -O1). */
        if (in->op == IR_TRUNC && in->a >= 0 && in->width > 0
            && (int)in->imm == in->width) {
            in->op = IR_COPY;
            in->b = -1;
            in->imm = 0;
            changed = 1;
            continue;
        }

        if (in->op == IR_TRUNC && in->a >= 0 && in->a < nv && def_cnt[in->a] == 1
            && udef[in->a] >= 0) {
            const IRInst *inner = &fn->insts.data[udef[in->a]];
            if ((inner->op == IR_SEXT || inner->op == IR_ZEXT) && inner->a >= 0) {
                int src_w = (int)inner->imm > 0 ? (int)inner->imm : 4;
                if (in->width == src_w) {
                    in->op = IR_COPY;
                    in->a = inner->a;
                    in->b = -1;
                    in->imm = 0;
                    changed = 1;
                }
            } else if (inner->op == IR_COPY && inner->a >= 0) {
                in->a = inner->a;
                changed = 1;
            }
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval); free(use_cnt);
    return changed;
}


/* Commute commutative ALU so a dying sole-use operand sits in `a`.
 * Lets 2-addr isel overwrite the BAND/imm result (`mov i; and; xor b`)
 * instead of copying the long-lived peer (`mov b; xor mask`) — gcc ifconv. */
static int opt_commute_dying_lhs(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_SELECT || in->op == IR_RETURN) && in->c >= 0
            && in->c < nv)
            use_cnt[in->c]++;
    }
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->is_float) continue;
        if (in->op != IR_BXOR && in->op != IR_BAND && in->op != IR_BOR
            && in->op != IR_ADD)
            continue;
        if (in->a < 0 || in->b < 0 || in->a >= nv || in->b >= nv) continue;
        if (udef[in->b] < 0 || use_cnt[in->b] != 1) continue;
        const IRInst *db = &fn->insts.data[udef[in->b]];
        if (db->op != IR_BAND && db->op != IR_BOR && db->op != IR_ADD
            && db->op != IR_MUL && db->op != IR_SHL)
            continue;
        /* Prefer overwriting the sole-use BAND/etc on the left.  When both
         * operands die (ifconv: and-result and peer phi b), still swap so
         * 2-addr coalesces onto the local and-result, not onto b. */
        if (use_cnt[in->a] == 1 && udef[in->a] >= 0) {
            const IRInst *da = &fn->insts.data[udef[in->a]];
            int a_local = da->op == IR_BAND || da->op == IR_BOR || da->op == IR_ADD
                || da->op == IR_MUL || da->op == IR_SHL;
            if (a_local)
                continue; /* already have local dying def on lhs */
        }
        IRValue t = in->a;
        in->a = in->b;
        in->b = t;
        changed = 1;
    }
    free(def_cnt); free(udef); free(use_cnt);
    return changed;
}

/* Code sinking (gcc -ftree-sink). */
/* Sink ADD(base, imm) / ADD(imm, base) past the last use of `base` when the
 * result is only needed after that point.  Enables in-place `add $imm, %base`
 * (gcc combine_stack work: xor with x, then `add $3, %edi`, xor again). */
static int opt_sink_add_imm_after_base(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_ADD || in->is_float || in->dst < 0 || in->dst >= nv)
            continue;
        if (def_cnt[in->dst] != 1) continue;
        IRValue base = -1;
        if (in->b >= 0 && in->b < nv && is_const[in->b]
            && in->a >= 0 && in->a < nv && !is_const[in->a])
            base = in->a;
        else if (in->a >= 0 && in->a < nv && is_const[in->a]
                 && in->b >= 0 && in->b < nv && !is_const[in->b])
            base = in->b;
        else
            continue;
        if (def_cnt[base] < 1) continue;

        int last_base = -1;
        int first_res = -1;
        for (size_t j = 0; j < fn->insts.len; j++) {
            if (j == i) continue;
            IRInst *u = &fn->insts.data[j];
            int hit_b = 0, hit_r = 0;
            int skip_base = 0;
            /* Phi writebacks `phi = COPY base` must not extend last_base:
             * sinking ADD(base,imm) past them makes 2-addr ADD clobber the
             * coalesced phi color (ifconv even: trailing `mov a, t`). */
            if (u->op == IR_COPY && u->a == base && u->dst >= 0
                && u->dst < nv && def_cnt[u->dst] >= 2)
                skip_base = 1;
            if (u->op != IR_LABEL && u->op != IR_BR && u->op != IR_DBG_VALUE) {
                if (u->a == base && !skip_base) hit_b = 1;
                if (u->a == in->dst) hit_r = 1;
            }
            if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM) {
                if (u->b == base) hit_b = 1;
                if (u->b == in->dst) hit_r = 1;
            }
            if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c == base)
                hit_b = 1;
            if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c == in->dst)
                hit_r = 1;
            if (u->op == IR_CALL || u->op == IR_ASM) {
                for (int k = 0; k < u->call_nargs; k++) {
                    if (u->call_args[k] == base) hit_b = 1;
                    if (u->call_args[k] == in->dst) hit_r = 1;
                }
            }
            if (hit_b && (int)j > last_base) last_base = (int)j;
            if (hit_r && (first_res < 0 || (int)j < first_res))
                first_res = (int)j;
        }
        if (last_base < 0 || first_res < 0) continue;
        /* ADD must currently sit before last base use; result only after. */
        if ((int)i >= last_base) continue;
        if (first_res <= last_base) continue;
        /* Same block only — avoid sinking across control flow. */
        /* Find block bounds containing i and last_base. */
        int same_blk = 1;
        for (size_t j = i; j <= (size_t)last_base; j++) {
            if (fn->insts.data[j].op == IR_LABEL || fn->insts.data[j].op == IR_BR
                || fn->insts.data[j].op == IR_CBR || fn->insts.data[j].op == IR_CALL
                || fn->insts.data[j].op == IR_ASM) {
                same_blk = 0; break;
            }
        }
        if (!same_blk) continue;

        IRInst moved = *in;
        /* Remove at i, insert after last_base (adjust if last_base shifts). */
        memmove(&fn->insts.data[i], &fn->insts.data[i + 1],
                (fn->insts.len - i - 1) * sizeof(IRInst));
        fn->insts.len--;
        size_t dest = (size_t)last_base; /* after removal, last_base index-1 if > i */
        if ((size_t)last_base > i) dest = (size_t)last_base - 1;
        dest += 1; /* insert after */
        if (dest > fn->insts.len) dest = fn->insts.len;
        memmove(&fn->insts.data[dest + 1], &fn->insts.data[dest],
                (fn->insts.len - dest) * sizeof(IRInst));
        fn->insts.data[dest] = moved;
        fn->insts.len++;
        /* Prefer in-place: put const on b, base on a for 2-addr ADD. */
        {
            IRInst *ad = &fn->insts.data[dest];
            if (ad->a >= 0 && ad->a < nv && is_const[ad->a]
                && ad->b >= 0 && ad->b < nv && !is_const[ad->b]) {
                IRValue tmp = ad->a; ad->a = ad->b; ad->b = tmp;
            }
        }
        changed = 1;
        break;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

static int opt_sink(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++) {
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;
    }

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (!o1_inst_is_pure_arith(in->op)) continue;
        if (in->is_float || in->dst < 0 || in->dst >= nv) continue;
        if (def_cnt[in->dst] != 1) continue;
        int db = inst_blk[i];
        if (db < 0) continue;

        int use_blk = -1;
        int multi = 0;
        int nuses = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            if ((size_t)j == i) continue;
            IRInst *u = &fn->insts.data[j];
            int hit = 0;
            if (u->op != IR_LABEL && u->op != IR_BR && u->op != IR_ADDR && u->a == in->dst)
                hit = 1;
            if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM && u->b == in->dst)
                hit = 1;
            if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c == in->dst) hit = 1;
            if (u->op == IR_RETURN && u->d == in->dst) hit = 1;
            if (u->op == IR_CALL || u->op == IR_ASM) {
                if (u->op == IR_CALL && u->call_callee == in->dst) hit = 1;
                for (int k = 0; k < u->call_nargs; k++)
                    if (u->call_args[k] == in->dst) hit = 1;
            }
            if (!hit) continue;
            nuses++;
            int ub = inst_blk[j];
            if (ub < 0) { multi = 1; break; }
            if (use_blk < 0) use_blk = ub;
            else if (use_blk != ub) { multi = 1; break; }
        }
        if (multi || use_blk < 0 || nuses == 0 || use_blk == db) continue;
        if (cfg.blocks[use_blk].num_preds != 1) continue;
        if (cfg.blocks[use_blk].preds[0] != db) continue;
        int is_succ = 0;
        for (size_t s = 0; s < cfg.blocks[db].num_succs; s++) {
            if (cfg.blocks[db].succs[s] == use_blk) { is_succ = 1; break; }
        }
        if (!is_succ) continue;
        int has_call = 0;
        for (size_t j = i + 1; j < cfg.blocks[db].end; j++) {
            if (fn->insts.data[j].op == IR_CALL || fn->insts.data[j].op == IR_ASM) {
                has_call = 1;
                break;
            }
        }
        if (has_call) continue;

        IRInst moved = *in;
        size_t dest = cfg.blocks[use_blk].start;
        if (dest < fn->insts.len && fn->insts.data[dest].op == IR_LABEL) dest++;
        memmove(&fn->insts.data[i], &fn->insts.data[i + 1],
                (fn->insts.len - i - 1) * sizeof(IRInst));
        fn->insts.len--;
        if (dest > i) dest--;
        if (dest > fn->insts.len) dest = fn->insts.len;
        memmove(&fn->insts.data[dest + 1], &fn->insts.data[dest],
                (fn->insts.len - dest) * sizeof(IRInst));
        fn->insts.data[dest] = moved;
        fn->insts.len++;
        changed = 1;
        break;
    }

    free(inst_blk);
    free(def_cnt); free(udef);
    cfg_free(&cfg);
    return changed;
}

/* PHI optimization (gcc -fssa-phiopt):
 * if (a == b) r = a; else r = b;  ->  r = b on both arms. */
static int opt_phiopt(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 6 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    int changed = 0;

    for (size_t bi = 0; bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
        int t = cfg_find_label(&cfg, (int)cbr->imm);
        int f = cfg_find_label(&cfg, cbr->b);
        if (t < 0 || f < 0) continue;
        if (cfg.blocks[t].num_succs != 1 || cfg.blocks[f].num_succs != 1) continue;
        if (cfg.blocks[t].succs[0] != cfg.blocks[f].succs[0]) continue;
        if (cfg.blocks[t].num_preds != 1 || cfg.blocks[f].num_preds != 1) continue;

        int cmp_i = udef[cbr->a];
        if (cmp_i < 0) continue;
        const IRInst *cmp = &fn->insts.data[cmp_i];
        if (cmp->op != IR_EQ || cmp->is_float) continue;
        IRValue a = cmp->a, b = cmp->b;
        if (a < 0 || b < 0) continue;

        IRValue t_val = -1, f_val = -1, phi = -1;
        size_t t_copy = (size_t)-1, f_copy = (size_t)-1;
        for (size_t i = cfg.blocks[t].start; i < cfg.blocks[t].end; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_COPY && in->dst >= 0) {
                phi = in->dst;
                t_val = in->a;
                t_copy = i;
            }
        }
        for (size_t i = cfg.blocks[f].start; i < cfg.blocks[f].end; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_COPY && in->dst >= 0) {
                if (phi >= 0 && in->dst != phi) continue;
                f_val = in->a;
                f_copy = i;
                phi = in->dst;
            }
        }
        if (t_copy == (size_t)-1 || f_copy == (size_t)-1) continue;
        int ok = (t_val == a && f_val == b) || (t_val == b && f_val == a);
        if (!ok) continue;
        fn->insts.data[t_copy].a = b;
        fn->insts.data[f_copy].a = b;
        changed = 1;
        break;
    }

    /* SELECT form (after if-conversion):
     *   (a==b) ? a : b  →  b
     *   (a==b) ? b : a  →  a
     */
    if (!changed) {
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *sel = &fn->insts.data[i];
            if (sel->op != IR_SELECT || sel->is_float) continue;
            if (sel->a < 0 || sel->b < 0 || sel->c < 0) continue;
            if (sel->a >= nv || sel->b >= nv || sel->c >= nv) continue;
            IRValue cv = sel->c;
            for (int hop = 0; hop < 4 && cv >= 0 && cv < nv && udef[cv] >= 0; hop++) {
                IRInst *d = &fn->insts.data[udef[cv]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) {
                    cv = d->a;
                    continue;
                }
                break;
            }
            if (cv < 0 || cv >= nv || udef[cv] < 0) continue;
            IRInst *cmp = &fn->insts.data[udef[cv]];
            if (cmp->op != IR_EQ || cmp->is_float) continue;
            IRValue ca = cmp->a, cb = cmp->b;
            IRValue ta = sel->a, tb = sel->b;
            /* Peel COPY on arms and compare operands so SELECT(v8,v11,EQ(v8,v11))
             * still matches when v8 is COPY of the IV (phiopt after ifcvt). */
            for (int hop = 0; hop < 4 && ta >= 0 && ta < nv && udef[ta] >= 0; hop++) {
                IRInst *d = &fn->insts.data[udef[ta]];
                if (d->op != IR_COPY) break;
                ta = d->a;
            }
            for (int hop = 0; hop < 4 && tb >= 0 && tb < nv && udef[tb] >= 0; hop++) {
                IRInst *d = &fn->insts.data[udef[tb]];
                if (d->op != IR_COPY) break;
                tb = d->a;
            }
            for (int hop = 0; hop < 4 && ca >= 0 && ca < nv && udef[ca] >= 0; hop++) {
                IRInst *d = &fn->insts.data[udef[ca]];
                if (d->op != IR_COPY) break;
                ca = d->a;
            }
            for (int hop = 0; hop < 4 && cb >= 0 && cb < nv && udef[cb] >= 0; hop++) {
                IRInst *d = &fn->insts.data[udef[cb]];
                if (d->op != IR_COPY) break;
                cb = d->a;
            }
            IRValue keep = -1;
            if (ta == ca && tb == cb) keep = sel->b; /* false arm, unpeeled */
            else if (ta == cb && tb == ca) keep = sel->a;
            if (keep < 0) continue;
            sel->op = IR_COPY;
            sel->a = keep;
            sel->b = -1;
            sel->c = -1;
            changed = 1;
            break;
        }
        free(is_const); free(cval);
    }

    free(def_cnt); free(udef);
    cfg_free(&cfg);
    return changed;
}

/* Move loop-invariant stores out of natural loops (gcc -fmove-loop-stores).
 * Limits (correctness): single exit, dominates latch, GADDR/ALLOCA addr,
 * invariant value, no other mem/call in loop. */
static int opt_move_loop_stores(const IRModule *ir, IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;
    (void)ir;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;

            char *in_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_loop, 0, cfg.num ? cfg.num : 1);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int grew = 1;
            while (grew) {
                grew = 0;
                for (size_t x = 0; x < cfg.num; x++) {
                    if (in_loop[x] || !domtree_dominates(&dt, header, (int)x))
                        continue;
                    for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++) {
                        if (in_loop[cfg.blocks[x].succs[ps]]) {
                            in_loop[x] = 1;
                            grew = 1;
                            break;
                        }
                    }
                }
            }

            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *st = &fn->insts.data[i];
                if (st->op != IR_STORE_PTR && st->op != IR_STORE) continue;
                int sb = inst_blk[i];
                if (sb < 0 || !in_loop[sb] || st->is_volatile) continue;
                /* Store must execute every iteration: its block dominates
                 * the latch (covers header and straight-line body blocks;
                 * conditional stores stay put). */
                if (!domtree_dominates(&dt, sb, (int)latch)) continue;
                if (st->op != IR_STORE_PTR && st->op != IR_STORE) continue;
                IRValue addr = st->a, val = st->b;
                if (addr < 0 || val < 0 || addr >= nv) continue;
                /* Address: GADDR/GADDR_TLS or ALLOCA/ADDR(alloca). */
                if (udef[addr] < 0) continue;
                {
                    const IRInst *ad = &fn->insts.data[udef[addr]];
                    if (ad->op != IR_GADDR && ad->op != IR_GADDR_TLS
                        && ad->op != IR_ALLOCA && ad->op != IR_ADDR)
                        continue;
                    if (ad->op == IR_ADDR) {
                        if (ad->a < 0 || ad->a >= nv || udef[ad->a] < 0) continue;
                        const IRInst *al = &fn->insts.data[udef[ad->a]];
                        if (al->op != IR_ALLOCA) continue;
                    }
                }

                int addr_inv = 1, val_inv = 1;
                if (addr < nv && udef[addr] >= 0) {
                    const IRInst *adef = &fn->insts.data[udef[addr]];
                    /* GADDR/GADDR_TLS name a fixed symbol — invariant even
                     * when the IR_GADDR itself sits inside the loop. */
                    if (adef->op != IR_GADDR && adef->op != IR_GADDR_TLS) {
                        int db = inst_blk[udef[addr]];
                        if (db >= 0 && in_loop[db]) addr_inv = 0;
                    }
                }
                if (val < nv && !is_const[val] && udef[val] >= 0) {
                    int db = inst_blk[udef[val]];
                    if (db >= 0 && in_loop[db]) val_inv = 0;
                }
                if (!addr_inv || !val_inv) continue;

                int conflict = 0;
                for (size_t j = 0; j < fn->insts.len && !conflict; j++) {
                    if (j == i) continue;
                    int ob = inst_blk[j];
                    if (ob < 0 || !in_loop[ob]) continue;
                    IROpcode op = fn->insts.data[j].op;
                    if (op == IR_CALL || op == IR_ASM
                        || op == IR_STORE_PTR || op == IR_STORE
                        || op == IR_LOAD_PTR || op == IR_LOAD)
                        conflict = 1;
                }
                if (conflict) continue;

                int exit_b = -1;
                for (size_t b = 0; b < cfg.num; b++) {
                    if (!in_loop[b]) continue;
                    for (size_t su = 0; su < cfg.blocks[b].num_succs; su++) {
                        int s2 = cfg.blocks[b].succs[su];
                        if (!in_loop[s2]) {
                            if (exit_b < 0) exit_b = s2;
                            else if (exit_b != s2) exit_b = -2;
                        }
                    }
                    if (exit_b == -2) break;
                }
                if (exit_b < 0 || cfg.blocks[exit_b].num_preds != 1) continue;

                IRInst moved = *st;
                size_t dest = cfg.blocks[exit_b].start;
                if (dest < fn->insts.len && fn->insts.data[dest].op == IR_LABEL)
                    dest++;
                memmove(&fn->insts.data[i], &fn->insts.data[i + 1],
                        (fn->insts.len - i - 1) * sizeof(IRInst));
                fn->insts.len--;
                if (dest > i) dest--;
                if (dest > fn->insts.len) dest = fn->insts.len;
                memmove(&fn->insts.data[dest + 1], &fn->insts.data[dest],
                        (fn->insts.len - dest) * sizeof(IRInst));
                fn->insts.data[dest] = moved;
                fn->insts.len++;
                changed = 1;
                break;
            }
            free(in_loop);
            if (changed) break;
        }
    }

    free(inst_blk);
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt);
    cfg_free(&cfg);
    return changed;
}

/* ================================================================== */
/* More gcc -O1 alignment: bit-CCP, compare-elim, phiprop, FRE loads, */
/* SCEV copy-prop, IV canon, lifetime DSE, allocation DCE, reorder.   */
/* ================================================================== */

/* Bit CCP: from `t = x & K` used as CBR, on the true edge known bits of x
 * match K's zero bits cleared.  Practical subset: `if ((x & K) == 0)`
 * implies those bits of x are clear on the true edge — rewrite
 * `(x & K)` uses to 0. */
/* t = x & K; y = t + (x & M) with K&M==0 → y = x & (K|M).
 * Matches gcc bit-CCP rewriting t+(x&0xff) when t=x&0x80000000. */
static int opt_bit_disjoint_add(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len && !changed; i++) {
        IRInst *add = &fn->insts.data[i];
        if (add->op != IR_ADD || add->is_float) continue;
        if (add->a < 0 || add->b < 0 || add->a >= nv || add->b >= nv) continue;
        /* One side is t = x & K, other is x & M (or COPY thereof). */
        for (int swap = 0; swap < 2 && !changed; swap++) {
            IRValue t = swap ? add->b : add->a;
            IRValue lo = swap ? add->a : add->b;
            if (udef[t] < 0 || def_cnt[t] != 1) continue;
            const IRInst *bandt = &fn->insts.data[udef[t]];
            if (bandt->op != IR_BAND || bandt->is_float) continue;
            IRValue x = -1; int64_t K = 0;
            if (bandt->b >= 0 && bandt->b < nv && is_const[bandt->b]) {
                x = bandt->a; K = cval[bandt->b];
            } else if (bandt->a >= 0 && bandt->a < nv && is_const[bandt->a]) {
                x = bandt->b; K = cval[bandt->a];
            } else continue;
            if (x < 0 || K == 0) continue;
            IRValue lor = lo;
            for (int g = 0; g < 4 && lor >= 0 && lor < nv && udef[lor] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[lor]];
                if (d->op == IR_COPY) { lor = d->a; continue; }
                break;
            }
            if (lor < 0 || lor >= nv || udef[lor] < 0 || def_cnt[lor] != 1) continue;
            const IRInst *bandm = &fn->insts.data[udef[lor]];
            if (bandm->op != IR_BAND || bandm->is_float) continue;
            IRValue x2 = -1; int64_t M = 0;
            if (bandm->b >= 0 && bandm->b < nv && is_const[bandm->b]) {
                x2 = bandm->a; M = cval[bandm->b];
            } else if (bandm->a >= 0 && bandm->a < nv && is_const[bandm->a]) {
                x2 = bandm->b; M = cval[bandm->a];
            } else continue;
            IRValue xr = x, x2r = x2;
            for (int g = 0; g < 4; g++) {
                if (xr >= 0 && xr < nv && udef[xr] >= 0) {
                    const IRInst *d = &fn->insts.data[udef[xr]];
                    if (d->op == IR_COPY) { xr = d->a; continue; }
                }
                break;
            }
            for (int g = 0; g < 4; g++) {
                if (x2r >= 0 && x2r < nv && udef[x2r] >= 0) {
                    const IRInst *d = &fn->insts.data[udef[x2r]];
                    if (d->op == IR_COPY) { x2r = d->a; continue; }
                }
                break;
            }
            if (xr != x2r || (K & M) != 0) continue;
            /* Rewrite ADD into BAND x, (K|M). Reuse add's dst; need CONST for mask. */
            int64_t KM = (int64_t)((uint64_t)K | (uint64_t)M);
            IRValue cdst = fn->next_value_id++;
            opt_set_value_meta(fn, cdst, opt_val_width(fn, add->dst), 1, 0);
            IRInst cst = {0};
            cst.op = IR_CONST;
            cst.dst = cdst;
            cst.a = cst.b = -1;
            cst.imm = KM;
            cst.width = opt_val_width(fn, add->dst);
            cst.is_unsigned = 1;
            /* Insert CONST before ADD */
            IRInstArray out;
            out.cap = fn->insts.len + 2;
            out.len = 0;
            out.data = xmalloc(out.cap * sizeof(IRInst));
            for (size_t j = 0; j < fn->insts.len; j++) {
                if (j == i) opt_push_inst(&out, cst);
                opt_push_inst(&out, fn->insts.data[j]);
            }
            free(fn->insts.data);
            fn->insts = out;
            /* ADD is now at i+1 */
            IRInst *nw = &fn->insts.data[i + 1];
            nw->op = IR_BAND;
            nw->a = xr;
            nw->b = cdst;
            nw->is_unsigned = 1;
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* (x & K) == 0 is always true when 0 <= x < N <= K (K power of two).
 * Replace the CBR with BR to the true edge (gcc bit-CCP range). */
static int opt_bit_cbr_range(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv || udef[cbr->a] < 0)
            continue;
        const IRInst *cmp = &fn->insts.data[udef[cbr->a]];
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;
        IRValue tval = -1; int eq_zero = 0;
        if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b] && cval[cmp->b] == 0) {
            tval = cmp->a; eq_zero = (cmp->op == IR_EQ);
        } else if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a] && cval[cmp->a] == 0) {
            tval = cmp->b; eq_zero = (cmp->op == IR_EQ);
        } else continue;
        if (tval < 0 || udef[tval] < 0) continue;
        const IRInst *band = &fn->insts.data[udef[tval]];
        if (band->op != IR_BAND) continue;
        IRValue x = -1; int64_t K = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            x = band->a; K = cval[band->b];
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            x = band->b; K = cval[band->a];
        } else continue;
        if (x < 0 || K <= 0 || (K & (K - 1)) != 0) continue;
        IRValue xv = x;
        for (int g = 0; g < 8 && xv >= 0 && xv < nv && udef[xv] >= 0; g++) {
            const IRInst *d = &fn->insts.data[udef[xv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) { xv = d->a; continue; }
            break;
        }
        int64_t Nbound = -1;
        for (size_t ci = 0; ci < fn->insts.len; ci++) {
            const IRInst *c = &fn->insts.data[ci];
            /* Only LT bounds the IV above: a NE(x, lim) test (e.g. the
             * `c != (i != 15)` exit check) says nothing about x's range. */
            if (c->op != IR_LT || c->is_float) continue;
            int64_t lim = 0; IRValue iv = -1;
            if (c->b >= 0 && c->b < nv && is_const[c->b]) { iv = c->a; lim = cval[c->b]; }
            else continue;
            IRValue ivr = iv;
            for (int g = 0; g < 8 && ivr >= 0 && ivr < nv && udef[ivr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[ivr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { ivr = d->a; continue; }
                break;
            }
            if (ivr == xv && lim > 0 && (Nbound < 0 || lim < Nbound))
                Nbound = lim;
        }
        if (!(Nbound > 0 && Nbound <= K)) continue;
        int z_lab = eq_zero ? (int)cbr->imm : cbr->b;
        cbr->op = IR_BR;
        cbr->a = -1;
        cbr->b = -1;
        cbr->imm = z_lab;
        changed = 1;
    }

    /* After compare-elim: CBR(BAND(x,K)) — false edge is band==0.  Same
     * IV-range fact folds the branch before if-conversion. */
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv || udef[cbr->a] < 0)
            continue;
        IRValue cv = cbr->a;
        const IRInst *band = NULL;
        for (int hop = 0; hop < 4 && cv >= 0 && cv < nv && udef[cv] >= 0; hop++) {
            const IRInst *d = &fn->insts.data[udef[cv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                cv = d->a;
                continue;
            }
            if (d->op == IR_BAND && !d->is_float) band = d;
            break;
        }
        if (!band) continue;
        IRValue x = -1; int64_t K = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            x = band->a; K = cval[band->b];
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            x = band->b; K = cval[band->a];
        } else continue;
        if (x < 0 || K <= 0 || (K & (K - 1)) != 0) continue;
        IRValue xv = x;
        for (int g = 0; g < 8 && xv >= 0 && xv < nv && udef[xv] >= 0; g++) {
            const IRInst *d = &fn->insts.data[udef[xv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) { xv = d->a; continue; }
            break;
        }
        int64_t Nbound = -1;
        for (size_t ci = 0; ci < fn->insts.len; ci++) {
            const IRInst *c = &fn->insts.data[ci];
            /* Only LT bounds the IV above: a NE(x, lim) test (e.g. the
             * `c != (i != 15)` exit check) says nothing about x's range. */
            if (c->op != IR_LT || c->is_float) continue;
            int64_t lim = 0; IRValue iv = -1;
            if (c->b >= 0 && c->b < nv && is_const[c->b]) { iv = c->a; lim = cval[c->b]; }
            else continue;
            IRValue ivr = iv;
            for (int g = 0; g < 8 && ivr >= 0 && ivr < nv && udef[ivr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[ivr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { ivr = d->a; continue; }
                break;
            }
            if (ivr == xv && lim > 0 && (Nbound < 0 || lim < Nbound))
                Nbound = lim;
        }
        if (!(Nbound > 0 && Nbound <= K)) continue;
        /* CBR(BAND): false = zero. */
        {
            int z_lab = cbr->b;
            cbr->op = IR_BR;
            cbr->a = -1;
            cbr->b = -1;
            cbr->imm = z_lab;
        }
        changed = 1;
    }

    /* Same range fact on SELECT(cond, a, b) after if-conversion:
     * (x & K) == 0 is always true when 0 <= x < N <= K. */
    for (size_t i = 0; i < fn->insts.len && !changed; i++) {
        IRInst *sel = &fn->insts.data[i];
        if (sel->op != IR_SELECT || sel->is_float) continue;
        if (sel->c < 0 || sel->c >= nv || udef[sel->c] < 0) continue;
        IRValue cv = sel->c;
        const IRInst *node = &fn->insts.data[udef[cv]];
        for (int hop = 0; hop < 4 && cv >= 0 && cv < nv && udef[cv] >= 0; hop++) {
            const IRInst *d = &fn->insts.data[udef[cv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                cv = d->a;
                continue;
            }
            node = d;
            break;
        }
        IRValue tval = -1; int take_true = 0; int ok_shape = 0;
        if ((node->op == IR_EQ || node->op == IR_NE) && !node->is_float) {
            int eq_zero = 0;
            if (node->b >= 0 && node->b < nv && is_const[node->b] && cval[node->b] == 0) {
                tval = node->a; eq_zero = (node->op == IR_EQ);
            } else if (node->a >= 0 && node->a < nv && is_const[node->a] && cval[node->a] == 0) {
                tval = node->b; eq_zero = (node->op == IR_EQ);
            } else continue;
            if (tval < 0 || udef[tval] < 0) continue;
            const IRInst *band = &fn->insts.data[udef[tval]];
            if (band->op != IR_BAND) continue;
            ok_shape = 1;
            take_true = eq_zero; /* EQ→true arm, NE→false arm */
            /* reuse band via tval below */
        } else if (node->op == IR_BAND && !node->is_float) {
            /* SELECT(BAND): truth is nonzero; always-zero → false arm. */
            tval = node->dst >= 0 ? node->dst : cv;
            ok_shape = 1;
            take_true = 0;
        } else continue;
        if (!ok_shape || tval < 0) continue;
        const IRInst *band = (node->op == IR_BAND) ? node : &fn->insts.data[udef[tval]];
        if (band->op != IR_BAND) continue;
        IRValue x = -1; int64_t K = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            x = band->a; K = cval[band->b];
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            x = band->b; K = cval[band->a];
        } else continue;
        if (x < 0 || K <= 0 || (K & (K - 1)) != 0) continue;
        IRValue xv = x;
        for (int g = 0; g < 8 && xv >= 0 && xv < nv && udef[xv] >= 0; g++) {
            const IRInst *d = &fn->insts.data[udef[xv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) { xv = d->a; continue; }
            break;
        }
        int64_t Nbound = -1;
        for (size_t ci = 0; ci < fn->insts.len; ci++) {
            const IRInst *c = &fn->insts.data[ci];
            /* Only LT bounds the IV above: a NE(x, lim) test (e.g. the
             * `c != (i != 15)` exit check) says nothing about x's range. */
            if (c->op != IR_LT || c->is_float) continue;
            int64_t lim = 0; IRValue iv = -1;
            if (c->b >= 0 && c->b < nv && is_const[c->b]) { iv = c->a; lim = cval[c->b]; }
            else continue;
            IRValue ivr = iv;
            for (int g = 0; g < 8 && ivr >= 0 && ivr < nv && udef[ivr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[ivr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { ivr = d->a; continue; }
                break;
            }
            if (ivr == xv && lim > 0 && (Nbound < 0 || lim < Nbound))
                Nbound = lim;
        }
        if (!(Nbound > 0 && Nbound <= K)) continue;
        /* (x&K)==0 always. */
        sel->op = IR_COPY;
        sel->a = take_true ? sel->a : sel->b;
        sel->b = -1;
        sel->c = -1;
        changed = 1;
    }

    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}

static int opt_bit_ccp(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;

    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *term = &fn->insts.data[blk->end - 1];
        if (term->op != IR_CBR || term->a < 0 || term->a >= nv) continue;
        int cmp_i = udef[term->a];
        if (cmp_i < 0) continue;
        const IRInst *cmp = &fn->insts.data[cmp_i];
        /* (t == 0) or (t != 0) where t = x & K */
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;
        IRValue tval = -1;
        int64_t zero = 0;
        int have = 0;
        if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b] && cval[cmp->b] == 0
            && cmp->a >= 0 && cmp->a < nv) {
            tval = cmp->a; have = 1;
        } else if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a] && cval[cmp->a] == 0
                   && cmp->b >= 0 && cmp->b < nv) {
            tval = cmp->b; have = 1;
        }
        if (!have || udef[tval] < 0) continue;
        const IRInst *band = &fn->insts.data[udef[tval]];
        if (band->op != IR_BAND || band->is_float) continue;
        /* True edge of EQ-to-zero / false edge of NE-to-zero: t == 0. */
        int zblk = (cmp->op == IR_EQ)
            ? cfg_find_label(&cfg, (int)term->imm)
            : cfg_find_label(&cfg, term->b);
        if (zblk < 0 || cfg.blocks[zblk].num_preds != 1) continue;
        const CFGBlock *eb = &cfg.blocks[zblk];
        /* Replace uses of t with 0 in the zero edge block. */
        int any = 0;
        for (size_t i = eb->start; i < eb->end; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst == tval) continue;
            if ((in->op != IR_LABEL && in->op != IR_BR && in->op != IR_ADDR && in->a == tval)
                || (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == tval)
                || ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == tval))
                any = 1;
        }
        if (!any) continue;
        size_t ins = eb->start;
        if (ins < fn->insts.len && fn->insts.data[ins].op == IR_LABEL) ins++;
        int w = opt_val_width(fn, tval);
        IRValue z = o1_insert_const(fn, zero, w, 0, fn->loc, ins);
        size_t endb = eb->end + 1;
        if (endb > fn->insts.len) endb = fn->insts.len;
        for (size_t i = ins + 1; i < endb; i++) {
            if (o1_replace_use_val(&fn->insts.data[i], tval, z))
                changed = 1;
        }
        break;
    }

    /* After compare-elim: CBR(BAND(x,1)) — false edge is band==0.  Replace
     * uses of band with 0 there so BAND may become sole-use of the test. */
    for (size_t bi = 0; !changed && bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *term = &fn->insts.data[blk->end - 1];
        if (term->op != IR_CBR || term->a < 0 || term->a >= nv) continue;
        IRValue tval = term->a;
        int bi_def = udef[tval];
        int peel = 0;
        while (bi_def >= 0 && peel++ < 4) {
            const IRInst *d = &fn->insts.data[bi_def];
            if (d->op == IR_COPY && d->a >= 0 && d->a < nv) {
                tval = d->a;
                bi_def = udef[tval];
                continue;
            }
            break;
        }
        if (bi_def < 0) continue;
        const IRInst *band = &fn->insts.data[bi_def];
        if (band->op != IR_BAND || band->is_float) continue;
        int64_t mask = 0;
        int have_m = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            mask = cval[band->b]; have_m = 1;
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            mask = cval[band->a]; have_m = 1;
        }
        if (!have_m || mask != 1) continue;
        /* CBR(BAND): true = nonzero, false = zero. */
        int zblk = cfg_find_label(&cfg, term->b);
        if (zblk < 0 || cfg.blocks[zblk].num_preds != 1) continue;
        const CFGBlock *eb = &cfg.blocks[zblk];
        /* Replace BAND dst (and CBR cond if it is a COPY of it). */
        IRValue band_dst = band->dst;
        IRValue reps[2];
        int nrep = 0;
        reps[nrep++] = band_dst;
        if (term->a != band_dst) reps[nrep++] = term->a;
        int any = 0;
        for (size_t i = eb->start; i < eb->end; i++) {
            const IRInst *in = &fn->insts.data[i];
            for (int r = 0; r < nrep; r++) {
                IRValue tv = reps[r];
                if (in->dst == tv) continue;
                if ((in->op != IR_LABEL && in->op != IR_BR && in->op != IR_ADDR
                     && in->a == tv)
                    || (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                        && in->b == tv)
                    || ((in->op == IR_RETURN || in->op == IR_SELECT)
                        && in->c == tv))
                    any = 1;
                if (in->op == IR_CALL || in->op == IR_ASM) {
                    if (in->op == IR_CALL && in->call_callee == tv) any = 1;
                    for (int k = 0; k < in->call_nargs; k++)
                        if (in->call_args[k] == tv) any = 1;
                }
            }
        }
        /* Fold ADD(y, band) in this block when its result is only used on
         * the zero edge: band==0 there so ADD becomes y. */
        {
            int folded = 0;
            for (size_t i = blk->start; i + 1 < blk->end; i++) {
                IRInst *ad = &fn->insts.data[i];
                if (ad->op != IR_ADD || ad->is_float) continue;
                IRValue y = -1;
                if (ad->a == band_dst) y = ad->b;
                else if (ad->b == band_dst) y = ad->a;
                else continue;
                if (y < 0) continue;
                /* All uses of ad->dst must be in the zero block (or none). */
                int ok = 1, saw = 0;
                for (size_t ui = 0; ui < fn->insts.len; ui++) {
                    const IRInst *u = &fn->insts.data[ui];
                    int uses = 0;
                    if (u->op != IR_LABEL && u->op != IR_BR && u->op != IR_ADDR
                        && u->a == ad->dst) uses = 1;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == ad->dst) uses = 1;
                    if ((u->op == IR_RETURN || u->op == IR_SELECT)
                        && u->c == ad->dst) uses = 1;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == ad->dst) uses = 1;
                    }
                    if (!uses) continue;
                    saw = 1;
                    if (ui < eb->start || ui >= eb->end) { ok = 0; break; }
                }
                if (!ok || !saw) continue;
                ad->op = IR_COPY;
                ad->a = y;
                ad->b = -1;
                folded = 1;
                changed = 1;
            }
            if (folded) break;
        }
        if (!any) continue;
        size_t ins = eb->start;
        if (ins < fn->insts.len && fn->insts.data[ins].op == IR_LABEL) ins++;
        int w = opt_val_width(fn, band_dst);
        IRValue z = o1_insert_const(fn, 0, w, 0, fn->loc, ins);
        size_t endb = eb->end + 1;
        if (endb > fn->insts.len) endb = fn->insts.len;
        for (size_t i = ins + 1; i < endb; i++) {
            for (int r = 0; r < nrep; r++) {
                if (o1_replace_use_val(&fn->insts.data[i], reps[r], z))
                    changed = 1;
            }
        }
        break;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}


/* Fold a proven-always-true (x&K)==0 branch into `t = x & (K|M)` when the
 * zero edge computes t+(x&M) with disjoint K,M and a counted IV bound N<=K
 * (K power of two) proves the nonzero edge dead — gcc bit-CCP shape. */
static int opt_bit_mask_ifconv(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;

    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
        int cmp_i = udef[cbr->a];
        if (cmp_i < 0) continue;
        const IRInst *cmp = &fn->insts.data[cmp_i];
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;
        IRValue tval = -1;
        int eq_zero = 0;
        if (cmp->b >= 0 && cmp->b < nv && is_const[cmp->b] && cval[cmp->b] == 0
            && cmp->a >= 0 && cmp->a < nv) {
            tval = cmp->a; eq_zero = (cmp->op == IR_EQ);
        } else if (cmp->a >= 0 && cmp->a < nv && is_const[cmp->a] && cval[cmp->a] == 0
                   && cmp->b >= 0 && cmp->b < nv) {
            tval = cmp->b; eq_zero = (cmp->op == IR_EQ);
        } else continue;
        if (tval < 0 || udef[tval] < 0 || def_cnt[tval] != 1) continue;
        const IRInst *band = &fn->insts.data[udef[tval]];
        if (band->op != IR_BAND || band->is_float) continue;
        IRValue x = -1; int64_t K = 0; int k_is_b = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            x = band->a; K = cval[band->b]; k_is_b = 1;
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            x = band->b; K = cval[band->a]; k_is_b = 0;
        } else continue;
        if (x < 0 || K <= 0 || (K & (K - 1)) != 0) continue; /* K power of 2 */

        int z_lab = eq_zero ? (int)cbr->imm : cbr->b;
        int n_lab = eq_zero ? cbr->b : (int)cbr->imm;
        int zblk = cfg_find_label(&cfg, z_lab);
        int nblk = cfg_find_label(&cfg, n_lab);
        if (zblk < 0 || nblk < 0) continue;
        if (cfg.blocks[zblk].num_preds != 1 || cfg.blocks[nblk].num_preds != 1)
            continue;
        if (cfg.blocks[zblk].num_succs != 1 || cfg.blocks[nblk].num_succs != 1)
            continue;
        if (cfg.blocks[zblk].succs[0] != cfg.blocks[nblk].succs[0]) continue;

        /* Peel x to root */
        IRValue xv = x;
        for (int g = 0; g < 8 && xv >= 0 && xv < nv && udef[xv] >= 0; g++) {
            const IRInst *d = &fn->insts.data[udef[xv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) { xv = d->a; continue; }
            break;
        }
        int64_t Nbound = -1;
        for (size_t ci = 0; ci < fn->insts.len; ci++) {
            const IRInst *c = &fn->insts.data[ci];
            if (c->op != IR_LT || c->is_float) continue;
            int64_t lim = 0; IRValue iv = -1;
            if (c->b >= 0 && c->b < nv && is_const[c->b]) { iv = c->a; lim = cval[c->b]; }
            else if (c->a >= 0 && c->a < nv && is_const[c->a]) { iv = c->b; lim = cval[c->a]; }
            else continue;
            IRValue ivr = iv;
            for (int g = 0; g < 8 && ivr >= 0 && ivr < nv && udef[ivr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[ivr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { ivr = d->a; continue; }
                break;
            }
            if (ivr == xv && lim > 0 && (Nbound < 0 || lim < Nbound))
                Nbound = lim;
        }
        if (!(Nbound > 0 && Nbound <= K)) continue;

        /* Find M = low mask on zero edge */
        int64_t M = -1; IRValue low_dst = -1;
        for (size_t i = cfg.blocks[zblk].start; i < cfg.blocks[zblk].end; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op != IR_BAND || in->is_float || in->dst < 0) continue;
            int64_t mc = 0; IRValue ox = -1;
            if (in->b >= 0 && in->b < nv && is_const[in->b]) { ox = in->a; mc = cval[in->b]; }
            else if (in->a >= 0 && in->a < nv && is_const[in->a]) { ox = in->b; mc = cval[in->a]; }
            else continue;
            IRValue oxr = ox;
            for (int g = 0; g < 8 && oxr >= 0 && oxr < nv && udef[oxr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[oxr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { oxr = d->a; continue; }
                break;
            }
            if (oxr == xv && (K & mc) == 0) { M = mc; low_dst = in->dst; break; }
        }
        if (M < 0 || low_dst < 0) continue;

        int64_t KM = K | M;
        IRValue k_ssa = k_is_b ? band->b : band->a;
        if (k_ssa < 0 || k_ssa >= nv || udef[k_ssa] < 0) continue;
        IRInst *kc = &fn->insts.data[udef[k_ssa]];
        if (kc->op != IR_CONST || def_cnt[k_ssa] != 1) continue;
        kc->imm = KM;

        /* Always branch to zero edge */
        cbr->op = IR_BR;
        cbr->a = -1;
        cbr->b = -1;
        cbr->imm = z_lab;

        /* t+(x&M) -> COPY t  (t is now x&(K|M)) */
        for (size_t i = cfg.blocks[zblk].start; i < cfg.blocks[zblk].end; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_ADD && !in->is_float
                && ((in->a == tval && in->b == low_dst)
                    || (in->b == tval && in->a == low_dst))) {
                in->op = IR_COPY;
                in->a = tval;
                in->b = -1;
                in->imm = 0;
            }
        }
        changed = 1;
    }

    /* CBR(BAND) form after compare-elim (false = zero). */
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
        IRValue cv = cbr->a;
        const IRInst *band = NULL;
        for (int hop = 0; hop < 4 && cv >= 0 && cv < nv && udef[cv] >= 0; hop++) {
            const IRInst *d = &fn->insts.data[udef[cv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                cv = d->a;
                continue;
            }
            if (d->op == IR_BAND && !d->is_float) band = d;
            break;
        }
        if (!band || def_cnt[band->dst] != 1) continue;
        IRValue tval = band->dst;
        IRValue x = -1; int64_t K = 0; int k_is_b = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            x = band->a; K = cval[band->b]; k_is_b = 1;
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            x = band->b; K = cval[band->a]; k_is_b = 0;
        } else continue;
        if (x < 0 || K <= 0 || (K & (K - 1)) != 0) continue;

        int z_lab = cbr->b;
        int n_lab = (int)cbr->imm;
        int zblk = cfg_find_label(&cfg, z_lab);
        int nblk = cfg_find_label(&cfg, n_lab);
        if (zblk < 0 || nblk < 0) continue;
        if (cfg.blocks[zblk].num_preds != 1 || cfg.blocks[nblk].num_preds != 1)
            continue;
        if (cfg.blocks[zblk].num_succs != 1 || cfg.blocks[nblk].num_succs != 1)
            continue;
        if (cfg.blocks[zblk].succs[0] != cfg.blocks[nblk].succs[0]) continue;

        IRValue xv = x;
        for (int g = 0; g < 8 && xv >= 0 && xv < nv && udef[xv] >= 0; g++) {
            const IRInst *d = &fn->insts.data[udef[xv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) { xv = d->a; continue; }
            break;
        }
        int64_t Nbound = -1;
        for (size_t ci = 0; ci < fn->insts.len; ci++) {
            const IRInst *c = &fn->insts.data[ci];
            if (c->op != IR_LT || c->is_float) continue;
            int64_t lim = 0; IRValue iv = -1;
            if (c->b >= 0 && c->b < nv && is_const[c->b]) { iv = c->a; lim = cval[c->b]; }
            else if (c->a >= 0 && c->a < nv && is_const[c->a]) { iv = c->b; lim = cval[c->a]; }
            else continue;
            IRValue ivr = iv;
            for (int g = 0; g < 8 && ivr >= 0 && ivr < nv && udef[ivr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[ivr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { ivr = d->a; continue; }
                break;
            }
            if (ivr == xv && lim > 0 && (Nbound < 0 || lim < Nbound))
                Nbound = lim;
        }
        if (!(Nbound > 0 && Nbound <= K)) continue;

        int64_t M = -1; IRValue low_dst = -1;
        for (size_t i = cfg.blocks[zblk].start; i < cfg.blocks[zblk].end; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op != IR_BAND || in->is_float || in->dst < 0) continue;
            int64_t mc = 0; IRValue ox = -1;
            if (in->b >= 0 && in->b < nv && is_const[in->b]) { ox = in->a; mc = cval[in->b]; }
            else if (in->a >= 0 && in->a < nv && is_const[in->a]) { ox = in->b; mc = cval[in->a]; }
            else continue;
            IRValue oxr = ox;
            for (int g = 0; g < 8 && oxr >= 0 && oxr < nv && udef[oxr] >= 0; g++) {
                const IRInst *d = &fn->insts.data[udef[oxr]];
                if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                    || d->op == IR_TRUNC) { oxr = d->a; continue; }
                break;
            }
            if (oxr == xv && (K & mc) == 0) { M = mc; low_dst = in->dst; break; }
        }
        if (M < 0 || low_dst < 0) continue;

        int64_t KM = K | M;
        IRValue k_ssa = k_is_b ? band->b : band->a;
        if (k_ssa < 0 || k_ssa >= nv || udef[k_ssa] < 0) continue;
        IRInst *kc = &fn->insts.data[udef[k_ssa]];
        if (kc->op != IR_CONST || def_cnt[k_ssa] != 1) continue;
        kc->imm = KM;

        cbr->op = IR_BR;
        cbr->a = -1;
        cbr->b = -1;
        cbr->imm = z_lab;

        for (size_t i = cfg.blocks[zblk].start; i < cfg.blocks[zblk].end; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_ADD && !in->is_float
                && ((in->a == tval && in->b == low_dst)
                    || (in->b == tval && in->a == low_dst))) {
                in->op = IR_COPY;
                in->a = tval;
                in->b = -1;
                in->imm = 0;
            }
        }
        changed = 1;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}

/* Compare elimination at IR: t = a - b; c = (t == 0) -> c = (a == b)
 * (and !=).  Avoids a separate subtract when only the flag is needed
 * (gcc -fcompare-elim). */
/* Compare-elim (gcc -fcompare-elim / tree reassoc on predicates):
 *   (a-b)==0 → a==b
 *   EQ/NE(ADD(x,u), ADD(x,v)) → EQ/NE(u,v)  (cancel common addend)
 *   CBR(EQ/NE(BAND(x,m), 0|1)) → CBR(BAND) [swap when true on zero]
 *   so BAND+CBR fuses to `test $m, %reg` (any imm mask; peel TRUNC). */
static int opt_compare_elim(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 2) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR) continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv) use_cnt[in->b]++;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c >= 0 && in->c < nv)
            use_cnt[in->c]++;
    }
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *cmp = &fn->insts.data[i];
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;

        /* (a-b)==0 / !=0 → a ? b */
        {
            IRValue t = -1;
            if (cmp->a >= 0 && cmp->a < nv && cmp->b >= 0 && cmp->b < nv && is_const[cmp->b]
                && cval[cmp->b] == 0)
                t = cmp->a;
            else if (cmp->b >= 0 && cmp->b < nv && cmp->a >= 0 && cmp->a < nv && is_const[cmp->a]
                     && cval[cmp->a] == 0)
                t = cmp->b;
            if (t >= 0 && udef[t] >= 0 && def_cnt[t] == 1 && use_cnt[t] == 1) {
                IRInst *sub = &fn->insts.data[udef[t]];
                if (sub->op == IR_SUB && !sub->is_float && sub->a >= 0 && sub->b >= 0) {
                    cmp->a = sub->a;
                    cmp->b = sub->b;
                    changed = 1;
                }
            }
        }

        /* Cancel common ADD operand: EQ(ADD(x,u), ADD(x,v)) → EQ(u,v). */
        if (cmp->a >= 0 && cmp->a < nv && cmp->b >= 0 && cmp->b < nv
            && udef[cmp->a] >= 0 && udef[cmp->b] >= 0
            && def_cnt[cmp->a] == 1 && def_cnt[cmp->b] == 1
            && use_cnt[cmp->a] == 1 && use_cnt[cmp->b] == 1) {
            IRInst *da = &fn->insts.data[udef[cmp->a]];
            IRInst *db = &fn->insts.data[udef[cmp->b]];
            if (da->op == IR_ADD && db->op == IR_ADD && !da->is_float && !db->is_float
                && da->a >= 0 && da->b >= 0 && db->a >= 0 && db->b >= 0) {
                IRValue na = -1, nb = -1;
                if (da->a == db->a) { na = da->b; nb = db->b; }
                else if (da->a == db->b) { na = da->b; nb = db->a; }
                else if (da->b == db->a) { na = da->a; nb = db->b; }
                else if (da->b == db->b) { na = da->a; nb = db->a; }
                if (na >= 0 && nb >= 0 && na != nb) {
                    cmp->a = na;
                    cmp->b = nb;
                    changed = 1;
                }
            }
        }
    }

    /* CBR(EQ/NE(BAND(x,m), 0|1)) → CBR(BAND); swap when true on zero.
     * Peel TRUNC/ZEXT/SEXT/COPY on the cond (bool widen/narrow).  Any
     * constant mask: codegen fuses BAND+CBR to `test $m, %reg` (gcc sink). */
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *cbr = &fn->insts.data[i];
        if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv) continue;
        IRValue cv = cbr->a;
        for (int hop = 0; hop < 4 && cv >= 0 && cv < nv && udef[cv] >= 0
             && def_cnt[cv] == 1 && use_cnt[cv] == 1; hop++) {
            IRInst *d = &fn->insts.data[udef[cv]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                cv = d->a;
                continue;
            }
            break;
        }
        if (cv < 0 || cv >= nv || udef[cv] < 0 || def_cnt[cv] != 1
            || use_cnt[cv] != 1)
            continue;
        IRInst *cmp = &fn->insts.data[udef[cv]];
        if ((cmp->op != IR_EQ && cmp->op != IR_NE) || cmp->is_float) continue;
        IRValue bandv = -1;
        int64_t k = 0;
        int have_k = 0;
        if (cmp->a >= 0 && cmp->a < nv && cmp->b >= 0 && cmp->b < nv
            && is_const[cmp->b] && (cval[cmp->b] == 0 || cval[cmp->b] == 1)) {
            bandv = cmp->a; k = cval[cmp->b]; have_k = 1;
        } else if (cmp->a >= 0 && cmp->a < nv && cmp->b >= 0 && cmp->b < nv
                   && is_const[cmp->a] && (cval[cmp->a] == 0 || cval[cmp->a] == 1)) {
            bandv = cmp->b; k = cval[cmp->a]; have_k = 1;
        }
        if (!have_k) continue;
        if (bandv < 0 || bandv >= nv || udef[bandv] < 0 || def_cnt[bandv] != 1)
            continue;
        IRInst *band = &fn->insts.data[udef[bandv]];
        if (band->op != IR_BAND || band->is_float) continue;
        int has_mask = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b]
            && cval[band->b] != 0)
            has_mask = 1;
        else if (band->a >= 0 && band->a < nv && is_const[band->a]
                 && cval[band->a] != 0)
            has_mask = 1;
        if (!has_mask) continue;
        /* For mask!=1, only fold EQ/NE against 0 (band==0 / !=0).  Against 1
         * is only sound when band is boolean (mask==1). */
        int64_t mask_imm = 0;
        if (band->b >= 0 && band->b < nv && is_const[band->b])
            mask_imm = cval[band->b];
        else
            mask_imm = cval[band->a];
        if (mask_imm != 1 && k != 0) continue;
        /* Truth of CBR(BAND) ≡ band != 0.  Swap when cmp is true for band==0. */
        int true_when_zero = (cmp->op == IR_EQ && k == 0)
                          || (cmp->op == IR_NE && k == 1);
        cbr->a = bandv;
        if (true_when_zero) {
            int tmp = cbr->b;
            cbr->b = (int)cbr->imm;
            cbr->imm = tmp;
        }
        changed = 1;
    }

    free(def_cnt); free(udef); free(is_const); free(cval); free(use_cnt);
    return changed;
}

/* PHI propagation of loads (gcc -ftree-phiprop): when a join block loads
 * through a phi of two ADDR/GADDR values that both already hold the same
 * memory value in their preds, opt_local_mem already covers some cases.
 * Here: if both predecessors end with STORE_PTR to the same pointer SSA
 * that the join loads, forward the stored values via COPY (same pointer). */
static int opt_phiprop(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 6 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    int changed = 0;

    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *jb = &cfg.blocks[bi];
        if (jb->num_preds != 2) continue;
        int p0 = jb->preds[0], p1 = jb->preds[1];
        if (p0 < 0 || p1 < 0) continue;
        for (size_t i = jb->start; i < jb->end; i++) {
            IRInst *ld = &fn->insts.data[i];
            if (ld->op != IR_LOAD_PTR || ld->is_volatile) continue;
            if (ld->a < 0 || ld->a >= nv || def_cnt[ld->a] != 1) continue;
            /* Look for last STORE_PTR to same addr in each pred. */
            IRValue v0 = -1, v1 = -1;
            for (size_t j = cfg.blocks[p0].start; j < cfg.blocks[p0].end; j++) {
                IRInst *s = &fn->insts.data[j];
                if (s->op == IR_STORE_PTR && s->a == ld->a && !s->is_volatile)
                    v0 = s->b;
                if (s->op == IR_CALL || s->op == IR_ASM) v0 = -1;
            }
            for (size_t j = cfg.blocks[p1].start; j < cfg.blocks[p1].end; j++) {
                IRInst *s = &fn->insts.data[j];
                if (s->op == IR_STORE_PTR && s->a == ld->a && !s->is_volatile)
                    v1 = s->b;
                if (s->op == IR_CALL || s->op == IR_ASM) v1 = -1;
            }
            if (v0 < 0 || v1 < 0) continue;
            if (v0 == v1) {
                ld->op = IR_COPY;
                ld->a = v0;
                ld->b = -1;
                ld->imm = 0;
                changed = 1;
                break;
            }
            /* Different values: build a phi via COPY in each pred into a
             * fresh SSA, then COPY that — too heavy; skip unless same. */
        }
    }
    free(def_cnt); free(udef);
    cfg_free(&cfg);
    return changed;
}

/* FRE lite (gcc -ftree-fre): dominating identical pure binops become COPY.
 * Peels COPY chains and matches CONST operands by value so strength-reduced
 * or unrolled duplicates of `x / C` still CSE.  DIV/MOD require a nonzero
 * const divisor (same safety as before). */
static IRValue fre_peel_copy(const IRFunction *fn, const int *udef,
                             const int *def_cnt, IRValue v) {
    int nv = fn->next_value_id;
    int guard = 0;
    while (v >= 0 && v < nv && udef[v] >= 0 && def_cnt[v] == 1 && guard++ < 8) {
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op != IR_COPY) break;
        v = d->a;
    }
    return v;
}

static int fre_op_ok(IROpcode op) {
    /* DIV/MOD only: matching arbitrary ADD/MUL across blocks previously
     * miscompiled the self-hosted compiler (stage2 bus error). */
    return op == IR_DIV || op == IR_MOD;
}

static int fre_ops_match(const IRFunction *fn, const int *udef, const int *def_cnt,
                         const char *is_const, const int64_t *cval,
                         IRValue x, IRValue y) {
    int nv = fn->next_value_id;
    x = fre_peel_copy(fn, udef, def_cnt, x);
    y = fre_peel_copy(fn, udef, def_cnt, y);
    if (x == y) return 1;
    if (x < 0 || y < 0 || x >= nv || y >= nv) return 0;
    if (is_const[x] && is_const[y] && cval[x] == cval[y]) return 1;
    return 0;
}

static int opt_fre_div(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 2 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *a = &fn->insts.data[i];
        if (!fre_op_ok(a->op) || a->is_float) continue;
        if (a->dst < 0 || def_cnt[a->dst] != 1) continue;
        if ((a->op == IR_DIV || a->op == IR_MOD)
            && (a->b < 0 || a->b >= nv || !is_const[a->b] || cval[a->b] == 0))
            continue;
        int ba = inst_blk[i];
        if (ba < 0) continue;
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            IRInst *b = &fn->insts.data[j];
            if (b->op != a->op || b->is_float || b->is_unsigned != a->is_unsigned)
                continue;
            if (b->width != a->width) continue;
            if (b->dst < 0 || def_cnt[b->dst] != 1) continue;
            if (!fre_ops_match(fn, udef, def_cnt, is_const, cval, a->a, b->a))
                continue;
            if (!fre_ops_match(fn, udef, def_cnt, is_const, cval, a->b, b->b))
                continue;
            int bb = inst_blk[j];
            if (bb < 0 || !domtree_dominates(&dt, ba, bb)) continue;
            b->op = IR_COPY;
            b->a = a->dst;
            b->b = -1;
            b->imm = 0;
            changed = 1;
        }
    }
    free(inst_blk); free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* Pure integer bit builtins (gcc -ftree-builtin-call-dce): codegen lowers
 * these to a single instruction sequence over call_args[0] with no call,
 * no memory access and no trap.  scalar_opt's -O1 DCE drops them when the
 * result is unused (see scalar_opt.c); opt_pure_call_cse below folds a
 * dominated duplicate call with the same name and arguments into a COPY
 * of the first (gcc -O1 folds __builtin_popcount(x) twice in a loop to
 * one popcnt, and pure2(x)+pure2(x) to one call). */
static int o1_is_pure_bit_builtin(const IRInst *inst) {
    const char *n;
    if (!inst || inst->op != IR_CALL || inst->is_volatile) return 0;
    if (!inst->call_args || inst->call_nargs < 1 || inst->call_args[0] < 0)
        return 0;
    n = inst->call_name;
    if (!n || strncmp(n, "__builtin_", 10) != 0) return 0;
    return strstr(n, "clz") || strstr(n, "ctz") || strstr(n, "ffs")
        || strstr(n, "popcount") || strstr(n, "parity")
        || strstr(n, "clrsb") || strstr(n, "bswap");
}

/* Pure callees whose calls may CSE (gcc -fipa-pure-const + -ffunction-cse):
 * bit builtins (no memory access at all) and direct calls to static
 * functions with no stores/calls/asm (licm_fn_is_pure).  The latter need
 * the no-clobber scan below since they may read memory. */
static int o1_call_is_pure_cse(const IRModule *ir, const IRInst *in) {
    if (!in || in->op != IR_CALL || in->is_volatile) return 0;
    if (!in->call_name || in->call_callee >= 0 || !in->call_args) return 0;
    if (o1_is_pure_bit_builtin(in)) return 1;
    const IRFunction *callee = licm_find_fn(ir, in->call_name);
    return callee && licm_fn_is_pure(callee);
}

static int o1_range_clobbers_mem(const IRModule *ir, const IRFunction *fn,
                                 size_t lo, size_t hi) {
    for (size_t k = lo + 1; k < hi; k++) {
        const IRInst *in = &fn->insts.data[k];
        if (in->is_volatile) return 1;
        if (in->op == IR_STORE || in->op == IR_STORE_PTR
            || opt_op_vec_store(in->op))
            return 1;
        if (in->op == IR_CALL) {
            if (!o1_call_is_pure_cse(ir, in)) return 1;
        } else if (in->op == IR_ASM || in->op == IR_DYN_ALLOCA
                   || in->op == IR_STACK_SAVE || in->op == IR_STACK_RESTORE
                   || in->op == IR_LONGJMP) {
            return 1;
        }
    }
    return 0;
}

static int opt_pure_call_cse(const IRModule *ir, IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 2 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *a = &fn->insts.data[i];
        if (!o1_call_is_pure_cse(ir, a)) continue;
        if (a->dst < 0 || a->dst >= nv || def_cnt[a->dst] != 1) continue;
        int ba = inst_blk[i];
        if (ba < 0) continue;
        int a_is_bit = o1_is_pure_bit_builtin(a);
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            IRInst *b = &fn->insts.data[j];
            if (!o1_call_is_pure_cse(ir, b)) continue;
            if (b->dst < 0 || b->dst >= nv || def_cnt[b->dst] != 1) continue;
            if (strcmp(a->call_name, b->call_name) != 0) continue;
            if (a->call_nargs != b->call_nargs) continue;
            int args_eq = 1;
            for (int k = 0; k < a->call_nargs; k++)
                if (a->call_args[k] != b->call_args[k]) args_eq = 0;
            if (!args_eq) continue;
            if (opt_val_width(fn, a->dst) != opt_val_width(fn, b->dst)) continue;
            if (opt_val_unsigned(fn, a->dst) != opt_val_unsigned(fn, b->dst))
                continue;
            int bb = inst_blk[j];
            if (bb < 0 || !domtree_dominates(&dt, ba, bb)) continue;
            /* Bit builtins touch no memory (dominance suffices).  Pure
             * static callees may read memory the caller writes, so they
             * only fold within one block with no intervening write. */
            if (!a_is_bit
                && (bb != ba || o1_range_clobbers_mem(ir, fn, i, j)))
                continue;
            opt_free_inst_aux(b);
            b->op = IR_COPY;
            b->a = a->dst;
            b->b = -1;
            b->c = -1;
            b->d = -1;
            b->imm = 0;
            b->call_callee = -1;
            b->call_nargs = 0;
            changed = 1;
        }
    }
    free(inst_blk); free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* SCEV copy-prop lite (gcc -ftree-scev-cprop).
 * Textbook case only: IV init 0 in preheader, latch step +1, header
 * `iv < N` (N const > 0), unique exit — then exit-block uses of iv
 * become the constant N.  Mutates by collecting use indices first so
 * CFG block bounds are not trusted after CONST insertion. */
static int opt_scev_cprop(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds != 2) continue;

            /* Latch step: t = iv + 1, then optional COPY iv = t; or iv = iv + 1. */
            IRValue iv = -1;
            int found_step = 0;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op != IR_ADD || in->is_float) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b] || cval[in->b] != 1)
                    continue;
                if (in->a < 0 || in->dst < 0) continue;
                if (in->dst == in->a && def_cnt[in->a] >= 2) {
                    iv = in->a;
                    found_step = 1;
                    break;
                }
                /* t = iv + 1; later COPY iv = t */
                if (def_cnt[in->a] >= 2) {
                    int ok = 0;
                    for (size_t k = i + 1; k < cfg.blocks[latch].end; k++) {
                        IRInst *c = &fn->insts.data[k];
                        if (c->op == IR_COPY && c->dst == in->a && c->a == in->dst)
                            ok = 1;
                    }
                    if (ok) {
                        iv = in->a;
                        found_step = 1;
                        break;
                    }
                }
            }
            if (!found_step || iv < 0) continue;

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;
            int init0 = 0;
            for (size_t i = cfg.blocks[pre].start; i < cfg.blocks[pre].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_COPY && in->dst == iv && in->a >= 0 && in->a < nv
                    && is_const[in->a] && cval[in->a] == 0)
                    init0 = 1;
                if (in->op == IR_CONST && in->dst == iv && in->imm == 0)
                    init0 = 1;
            }
            if (!init0) continue;

            IRInst *cbr = NULL;
            for (size_t i = cfg.blocks[header].end; i-- > cfg.blocks[header].start; ) {
                if (fn->insts.data[i].op == IR_CBR) {
                    cbr = &fn->insts.data[i];
                    break;
                }
            }
            if (!cbr || cbr->a < 0 || cbr->a >= nv || udef[cbr->a] < 0) continue;
            IRInst *cmp = &fn->insts.data[udef[cbr->a]];
            if (cmp->op != IR_LT) continue; /* only iv < N */
            if (cmp->is_float) continue;
            if (cmp->a != iv) continue;
            if (cmp->b < 0 || cmp->b >= nv || !is_const[cmp->b]) continue;
            int64_t lim = cval[cmp->b];
            if (lim <= 0 || lim > 100000000) continue;

            char *in_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_loop, 0, cfg.num ? cfg.num : 1);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int grew = 1;
            while (grew) {
                grew = 0;
                for (size_t x = 0; x < cfg.num; x++) {
                    if (in_loop[x] || !domtree_dominates(&dt, header, (int)x))
                        continue;
                    for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++)
                        if (in_loop[cfg.blocks[x].succs[ps]]) {
                            in_loop[x] = 1; grew = 1; break;
                        }
                }
            }
            int exit_b = -1, nexit = 0;
            for (size_t b = 0; b < cfg.num; b++) {
                if (!in_loop[b]) continue;
                for (size_t su = 0; su < cfg.blocks[b].num_succs; su++) {
                    int s2 = cfg.blocks[b].succs[su];
                    if (!in_loop[s2]) { exit_b = s2; nexit++; }
                }
            }
            if (nexit != 1 || exit_b < 0) { free(in_loop); continue; }

            /* Collect exit-block use indices of iv BEFORE mutating IR. */
            size_t *uses = NULL;
            int nuses = 0, cap = 0;
            for (size_t i = cfg.blocks[exit_b].start; i < cfg.blocks[exit_b].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->dst == iv) continue;
                int hit = 0;
                if (in->op != IR_LABEL && in->op != IR_BR && in->op != IR_ADDR && in->a == iv)
                    hit = 1;
                if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == iv)
                    hit = 1;
                if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == iv) hit = 1;
                if (in->op == IR_CALL || in->op == IR_ASM) {
                    if (in->op == IR_CALL && in->call_callee == iv) hit = 1;
                    for (int k = 0; k < in->call_nargs; k++)
                        if (in->call_args[k] == iv) hit = 1;
                }
                if (!hit) continue;
                if (nuses >= cap) {
                    cap = cap ? cap * 2 : 4;
                    uses = xrealloc(uses, (size_t)cap * sizeof(size_t));
                }
                uses[nuses++] = i;
            }
            if (nuses == 0) { free(in_loop); free(uses); continue; }

            size_t ins = cfg.blocks[exit_b].start;
            if (ins < fn->insts.len && fn->insts.data[ins].op == IR_LABEL) ins++;
            int w = opt_val_width(fn, iv);
            IRValue kc = o1_insert_const(fn, lim, w, opt_val_unsigned(fn, iv),
                                         fn->loc, ins);
            /* Indices >= ins shifted by +1. */
            for (int u = 0; u < nuses; u++) {
                size_t ui = uses[u] + (uses[u] >= ins ? 1 : 0);
                if (o1_replace_use_val(&fn->insts.data[ui], iv, kc))
                    changed = 1;
            }
            free(uses);
            free(in_loop);
            break;
        }
    }
    free(inst_blk); free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}




/* SCEV exit-store: STORE of a loop value that is BXOR(sec, K) (or ADD)
 * of a secondary IV (init 0, const step) locked to primary iv < lim.
 * At exit the last body saw sec=(lim-1)*step → fold store to that const. */
static int opt_scev_exit_store(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds != 2) continue;

            /* Primary IV step +1 */
            IRValue iv = -1;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op != IR_ADD || in->is_float) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b] || cval[in->b] != 1)
                    continue;
                if (in->a < 0 || def_cnt[in->a] < 2) continue;
                int is_iv = 0;
                if (in->dst == in->a) is_iv = 1;
                else {
                    for (size_t k = i + 1; k < cfg.blocks[latch].end; k++) {
                        IRInst *c = &fn->insts.data[k];
                        if (c->op == IR_COPY && c->dst == in->a && c->a == in->dst)
                            is_iv = 1;
                    }
                }
                if (is_iv) { iv = in->a; break; }
            }
            if (iv < 0) continue;

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;
            int init0 = 0;
            for (size_t i = cfg.blocks[pre].start; i < cfg.blocks[pre].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_COPY && in->dst == iv && in->a >= 0 && in->a < nv
                    && is_const[in->a] && cval[in->a] == 0) init0 = 1;
                if (in->op == IR_CONST && in->dst == iv && in->imm == 0) init0 = 1;
            }
            if (!init0) continue;

            /* Limit from latch or header CBR: iv < lim */
            int64_t lim = -1;
            for (size_t bi2 = 0; bi2 < cfg.num; bi2++) {
                if (bi2 != (size_t)header && bi2 != latch) continue;
                const CFGBlock *b = &cfg.blocks[bi2];
                if (b->end == 0) continue;
                IRInst *cbr = &fn->insts.data[b->end - 1];
                if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= nv || udef[cbr->a] < 0)
                    continue;
                IRInst *cmp = &fn->insts.data[udef[cbr->a]];
                if (cmp->op != IR_LT || cmp->a != iv) continue;
                if (cmp->b < 0 || cmp->b >= nv || !is_const[cmp->b]) continue;
                lim = cval[cmp->b];
                break;
            }
            if (lim <= 0 || lim > 100000000) continue;

            /* Secondary IV: ADD sec, stepS with stepS const > 1, init 0. */
            IRValue sec = -1;
            int64_t stepS = 0;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op != IR_ADD || in->is_float) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b] || cval[in->b] <= 1)
                    continue;
                if (in->a < 0 || def_cnt[in->a] < 2) continue;
                int is_sec = 0;
                if (in->dst == in->a) is_sec = 1;
                else {
                    for (size_t k = i + 1; k < cfg.blocks[latch].end; k++) {
                        IRInst *c = &fn->insts.data[k];
                        if (c->op == IR_COPY && c->dst == in->a && c->a == in->dst)
                            is_sec = 1;
                    }
                }
                if (!is_sec || in->a == iv) continue;
                /* init 0 in preheader */
                int s0 = 0;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in2 = &fn->insts.data[j];
                    if (in2->op == IR_COPY && in2->dst == in->a && in2->a >= 0
                        && in2->a < nv && is_const[in2->a] && cval[in2->a] == 0)
                        s0 = 1;
                    if (in2->op == IR_CONST && in2->dst == in->a && in2->imm == 0)
                        s0 = 1;
                }
                if (!s0) continue;
                sec = in->a;
                stepS = cval[in->b];
                break;
            }
            if (sec < 0 || stepS <= 1) continue;

            /* Loop set + unique exit */
            char *in_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_loop, 0, cfg.num ? cfg.num : 1);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int grew = 1;
            while (grew) {
                grew = 0;
                for (size_t x = 0; x < cfg.num; x++) {
                    if (in_loop[x] || !domtree_dominates(&dt, header, (int)x))
                        continue;
                    for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++)
                        if (in_loop[cfg.blocks[x].succs[ps]]) {
                            in_loop[x] = 1; grew = 1; break;
                        }
                }
            }
            int exit_b = -1, nexit = 0;
            for (size_t b = 0; b < cfg.num; b++) {
                if (!in_loop[b]) continue;
                for (size_t su = 0; su < cfg.blocks[b].num_succs; su++) {
                    int s2 = cfg.blocks[b].succs[su];
                    if (!in_loop[s2]) { exit_b = s2; nexit++; }
                }
            }
            if (nexit != 1 || exit_b < 0) { free(in_loop); continue; }

            /* Exit STORE_PTR of phi v, where loop assigns v = BXOR(sec, K)
             * (possibly via COPY). Last body uses sec before step → (lim-1)*stepS. */
            for (size_t i = cfg.blocks[exit_b].start; i < cfg.blocks[exit_b].end; i++) {
                IRInst *st = &fn->insts.data[i];
                if (st->op != IR_STORE_PTR || st->is_volatile) continue;
                IRValue v = st->b;
                if (v < 0 || v >= nv || def_cnt[v] < 2) continue;
                /* Find BXOR(sec, K) feeding COPY v = xor_dst in loop */
                int64_t K = 0;
                int found = 0;
                for (size_t j = 0; j < fn->insts.len; j++) {
                    IRInst *c = &fn->insts.data[j];
                    if (c->op != IR_COPY || c->dst != v) continue;
                    int blk = -1;
                    for (size_t b = 0; b < cfg.num; b++)
                        if (j >= cfg.blocks[b].start && j < cfg.blocks[b].end) {
                            blk = (int)b; break;
                        }
                    if (blk < 0 || !in_loop[blk]) continue;
                    IRValue x = c->a;
                    if (x < 0 || x >= nv || udef[x] < 0) continue;
                    IRInst *xr = &fn->insts.data[udef[x]];
                    if (xr->op != IR_BXOR || xr->is_float) continue;
                    int64_t kc = 0; IRValue so = -1;
                    if (xr->b >= 0 && xr->b < nv && is_const[xr->b]) {
                        so = xr->a; kc = cval[xr->b];
                    } else if (xr->a >= 0 && xr->a < nv && is_const[xr->a]) {
                        so = xr->b; kc = cval[xr->a];
                    } else continue;
                    if (so != sec) continue;
                    K = kc;
                    found = 1;
                    break;
                }
                if (!found) continue;
                int64_t last = ((lim - 1) * stepS) ^ K;
                int w = opt_val_width(fn, v);
                size_t ins = i;
                IRValue kc = o1_insert_const(fn, last, w, 1, fn->loc, ins);
                /* store may have shifted */
                size_t si = i + (i >= ins ? 1 : 0);
                /* After insert at ins=i, store is at i+1 */
                si = i + 1;
                if (si < fn->insts.len && fn->insts.data[si].op == IR_STORE_PTR)
                    fn->insts.data[si].b = kc;
                else if (o1_replace_use_val(&fn->insts.data[i], v, kc))
                    { /* fallback */ }
                else {
                    /* find store again */
                    for (size_t k = 0; k < fn->insts.len; k++) {
                        IRInst *s2 = &fn->insts.data[k];
                        if (s2->op == IR_STORE_PTR && s2->b == v) {
                            s2->b = kc;
                            break;
                        }
                    }
                }
                changed = 1;
                break;
            }
            free(in_loop);
            if (changed) break;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* IV opts (gcc -fivopts subset): scale a counted IV when body uses are
 * homogeneous multiples (iv*A, iv+iv, (iv<<s)>>t), promote a secondary
 * step-A IV when the primary is trip-only, rewrite (iv+C)*A through a
 * matching secondary.  Do not bias iv through `(iv + x) + C` — gcc
 * keeps the trip IV and uses lea displacement instead. */
static IRValue o1_peel_copy(const IRFunction *fn, IRValue v, const int *udef,
                            const int *def_cnt, int nv, int max_peel) {
    int peel = 0;
    while (v >= 0 && v < nv && peel++ < max_peel && udef[v] >= 0
           && def_cnt[v] == 1) {
        const IRInst *d = &fn->insts.data[udef[v]];
        if (d->op != IR_COPY) break;
        v = d->a;
    }
    return v;
}

static int o1_inst_uses_val(const IRInst *in, IRValue iv) {
    if (in->op == IR_LABEL || in->op == IR_BR) return 0;
    if (in->op != IR_ADDR && in->a == iv) return 1;
    if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == iv)
        return 1;
    if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == iv) return 1;
    if (in->op == IR_CALL || in->op == IR_ASM) {
        if (in->op == IR_CALL && in->call_callee == iv) return 1;
        for (int k = 0; k < in->call_nargs; k++)
            if (in->call_args[k] == iv) return 1;
    }
    return 0;
}

static int o1_mul_overflow_bound(int64_t a, int64_t b, int64_t *out,
                                 int is_unsigned, int width) {
    if (a < 0 || b < 0) return 1;
    if (__builtin_mul_overflow(a, b, out)) return 1;
    if (width == 4) {
        if (is_unsigned) {
            if ((uint64_t)*out > 0xffffffffULL) return 1;
        } else if (*out > 0x7fffffffLL) {
            return 1;
        }
    } else if (width != 8) {
        return 1;
    }
    return 0;
}

/* Unsigned Euclidean GCD on the absolute values without a signed abs branch.
 * A prior fakecc bug if-converted `if (x<0) x=-x` into neg+cmp-on-neg+cmovl,
 * so signed gcd could return -G and IV scaling bailed on `G < 2`. */
static int64_t o1_igcd(int64_t a, int64_t b) {
    uint64_t ua = (uint64_t)a;
    uint64_t ub = (uint64_t)b;
    /* Two's-complement abs without a branch on the signed value: for negative
     * a, (uint64_t)a is large; xor/sub with the sign mask yields |a|. */
    uint64_t sa = 0u - (ua >> 63);
    uint64_t sb = 0u - (ub >> 63);
    ua = (ua ^ sa) - sa;
    ub = (ub ^ sb) - sb;
    while (ub) {
        uint64_t t = ua % ub;
        ua = ub;
        ub = t;
    }
    return (int64_t)ua;
}

/* Straight-line strength reduction (gcc -ftree-slsr): an additive tree
 * whose leaves are multiples of the same base collapses to one multiply.
 * Flatten ADD/SUB (and sole-use NEG / MUL-by-const / SHL-by-const leaves)
 * into (base -> coefficient) terms plus a constant, mod 2^width -- exact
 * for wrapping integer arithmetic, so signedness does not matter.  A leaf
 * is only folded away when every use of it is inside this tree (its
 * use count equals its occurrences in the flattened tree); leaves with
 * outside uses stay as plain variables.  Rewrite only
 * when the instruction estimate strictly improves.  Pointer bases
 * (ADDR/GADDR/ALLOCA) keep coefficient 1, as in opt_reassoc_add.  One
 * rewrite per rebuild; the caller runs scalar cleanup after each batch. */
static int slsr_occ_count(const IRValue *ov, const int *oc, int no, IRValue v) {
    for (int i = 0; i < no; i++)
        if (ov[i] == v) return oc[i];
    return 0;
}

static int opt_slsr_insert(IRFunction *fn, size_t at, IRInst in) {
    if (fn->insts.len + 1 > fn->insts.cap) {
        size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
        while (ncap < fn->insts.len + 1) ncap *= 2;
        fn->insts.cap = ncap;
        fn->insts.data = xrealloc(fn->insts.data, ncap * sizeof(IRInst));
    }
    if (at > fn->insts.len) at = fn->insts.len;
    memmove(&fn->insts.data[at + 1], &fn->insts.data[at],
            (fn->insts.len - at) * sizeof(IRInst));
    fn->insts.data[at] = in;
    fn->insts.len++;
    return 1;
}

static int opt_slsr(IRFunction *fn) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len < 4
        || fn_has_nonlocal_cf(fn))
        return 0;
    int total_changed = 0;
    for (int iter = 0; iter < 32; iter++) {
        int nv = fn->next_value_id;
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
        int *use_cnt = xmalloc((size_t)nv * sizeof(int));
        memset(use_cnt, 0, (size_t)nv * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                continue;
            if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < nv)
                use_cnt[in->b]++;
            if ((in->op == IR_RETURN || in->op == IR_SELECT)
                && in->c >= 0 && in->c < nv)
                use_cnt[in->c]++;
            if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
                use_cnt[in->d]++;
            if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv)
                use_cnt[in->dst]++;
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0
                    && in->call_callee < nv)
                    use_cnt[in->call_callee]++;
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue av = in->call_args[k];
                    if (av >= 0 && av < nv) use_cnt[av]++;
                }
            }
        }

        int did = 0;
        for (size_t ri = 0; ri < fn->insts.len && !did; ri++) {
            IRInst *root = &fn->insts.data[ri];
            if ((root->op != IR_ADD && root->op != IR_SUB) || root->is_float
                || root->is_volatile || (root->width != 4 && root->width != 8)
                || root->dst < 0 || root->dst >= nv || def_cnt[root->dst] != 1)
                continue;
            int rw = root->width;
            int runsgn = root->is_unsigned ? 1 : 0;
            SourceLoc rloc = root->loc;

            /* Occurrence counts under always-expand flattening: a leaf
             * may fold away only when use_cnt equals its tree occurrences
             * (e.g. d = x*3 used twice inside one sum). */
            IRValue occ_v[64];
            int occ_c[64];
            int nocc = 0;
            int occ_bad = 0;
            {
                IRValue os_v[64];
                int osp = 0;
                os_v[osp++] = root->b;
                os_v[osp++] = root->a;
                while (osp > 0 && !occ_bad) {
                    IRValue v = os_v[--osp];
                    v = o1_peel_copy(fn, v, udef, def_cnt, nv, 4);
                    if (v < 0 || v >= nv || is_const[v]) continue;
                    int di = udef[v];
                    if (di < 0 || def_cnt[v] != 1) continue;
                    const IRInst *d = &fn->insts.data[di];
                    if (d->is_volatile || d->is_float || d->width != rw) continue;
                    int cand = 0;
                    if (d->op == IR_ADD || d->op == IR_SUB) {
                        if (osp + 2 > 64) { occ_bad = 1; break; }
                        os_v[osp++] = d->b;
                        os_v[osp++] = d->a;
                        cand = 1;
                    } else if (d->op == IR_NEG && d->a >= 0) {
                        if (osp + 1 > 64) { occ_bad = 1; break; }
                        os_v[osp++] = d->a;
                        cand = 1;
                    } else if (d->op == IR_MUL
                               && ((d->a >= 0 && d->a < nv && is_const[d->a]
                                    && d->b >= 0 && d->b < nv && !is_const[d->b])
                                   || (d->b >= 0 && d->b < nv && is_const[d->b]
                                       && d->a >= 0 && d->a < nv && !is_const[d->a]))) {
                        cand = 1;
                    } else if (d->op == IR_SHL
                               && d->a >= 0 && d->a < nv && !is_const[d->a]
                               && d->b >= 0 && d->b < nv && is_const[d->b]) {
                        cand = 1;
                    }
                    if (cand) {
                        int slot = -1;
                        for (int t = 0; t < nocc; t++)
                            if (occ_v[t] == v) { slot = t; break; }
                        if (slot >= 0) occ_c[slot]++;
                        else if (nocc < 64) { occ_v[nocc] = v; occ_c[nocc] = 1; nocc++; }
                        else occ_bad = 1;
                    }
                }
            }
            if (occ_bad) continue;

            IRValue tb[16];
            int64_t tc[16];
            int nt = 0;
            uint64_t kacc = 0;
            int tree_ops = 0, mul_ops = 0, leaf_terms = 0, var_leaves = 0;
            int bad = 0;
            IRValue stk_v[64];
            int stk_s[64];
            int sp = 0;
            stk_v[sp] = root->b;
            stk_s[sp++] = (root->op == IR_SUB) ? -1 : 1;
            stk_v[sp] = root->a;
            stk_s[sp++] = 1;
            while (sp > 0 && !bad) {
                IRValue v = stk_v[--sp];
                int sgn = stk_s[sp];
                v = o1_peel_copy(fn, v, udef, def_cnt, nv, 4);
                if (v < 0 || v >= nv) { bad = 1; break; }
                if (is_const[v]) {
                    kacc += (sgn > 0) ? (uint64_t)cval[v] : (uint64_t)(0 - (uint64_t)cval[v]);
                    leaf_terms++;
                    continue;
                }
                int di = udef[v];
                int expanded = 0;
                int occ = slsr_occ_count(occ_v, occ_c, nocc, v);
                int fully_in_tree = (occ > 0 && use_cnt[v] == occ);
                if (di >= 0 && def_cnt[v] == 1) {
                    const IRInst *d = &fn->insts.data[di];
                    if (!d->is_volatile && !d->is_float && d->width == rw) {
                        if ((d->op == IR_ADD || d->op == IR_SUB) && fully_in_tree) {
                            if (sp + 2 > 64) { bad = 1; break; }
                            tree_ops++;
                            stk_v[sp] = d->b;
                            stk_s[sp++] = (d->op == IR_SUB) ? -sgn : sgn;
                            stk_v[sp] = d->a;
                            stk_s[sp++] = sgn;
                            expanded = 1;
                        } else if (d->op == IR_NEG && fully_in_tree && d->a >= 0) {
                            if (sp + 1 > 64) { bad = 1; break; }
                            tree_ops++;
                            mul_ops++;
                            stk_v[sp] = d->a;
                            stk_s[sp++] = -sgn;
                            expanded = 1;
                        } else if (d->op == IR_MUL && fully_in_tree) {
                            IRValue base = -1;
                            int64_t k = 0;
                            if (d->a >= 0 && d->a < nv && is_const[d->a]
                                && d->b >= 0 && d->b < nv && !is_const[d->b]) {
                                base = o1_peel_copy(fn, d->b, udef, def_cnt, nv, 4);
                                k = cval[d->a];
                            } else if (d->b >= 0 && d->b < nv && is_const[d->b]
                                       && d->a >= 0 && d->a < nv && !is_const[d->a]) {
                                base = o1_peel_copy(fn, d->a, udef, def_cnt, nv, 4);
                                k = cval[d->b];
                            }
                            if (base >= 0 && base < nv && !is_const[base]
                                && !(sgn < 0 && k == INT64_MIN)) {
                                int64_t coef = (sgn > 0) ? k : -k;
                                int slot = -1;
                                for (int t = 0; t < nt; t++)
                                    if (tb[t] == base) { slot = t; break; }
                                if (slot < 0 && nt >= 16) { bad = 1; break; }
                                if (slot >= 0) {
                                    if ((coef > 0 && tc[slot] > INT64_MAX - coef)
                                        || (coef < 0 && tc[slot] < INT64_MIN - coef)) {
                                        bad = 1; break;
                                    }
                                    tc[slot] += coef;
                                } else {
                                    tb[nt] = base; tc[nt] = coef; nt++;
                                }
                                tree_ops++;
                                mul_ops++;
                                leaf_terms++;
                                expanded = 1;
                            }
                        } else if (d->op == IR_SHL && fully_in_tree
                                   && d->a >= 0 && d->a < nv && !is_const[d->a]
                                   && d->b >= 0 && d->b < nv && is_const[d->b]) {
                            int64_t k = cval[d->b];
                            if (k >= 0 && k <= 62) {
                                IRValue base = o1_peel_copy(fn, d->a, udef, def_cnt, nv, 4);
                                int64_t coef = (int64_t)((uint64_t)1ULL << k);
                                if (sgn < 0) coef = -coef;
                                int slot = -1;
                                for (int t = 0; t < nt; t++)
                                    if (tb[t] == base) { slot = t; break; }
                                if (slot < 0 && nt >= 16) { bad = 1; break; }
                                if (slot >= 0) {
                                    if ((coef > 0 && tc[slot] > INT64_MAX - coef)
                                        || (coef < 0 && tc[slot] < INT64_MIN - coef)) {
                                        bad = 1; break;
                                    }
                                    tc[slot] += coef;
                                } else {
                                    tb[nt] = base; tc[nt] = coef; nt++;
                                }
                                tree_ops++;
                                mul_ops++;
                                leaf_terms++;
                                expanded = 1;
                            }
                        }
                    }
                }
                if (expanded) continue;
                /* Plain variable leaf with coefficient sgn. */
                {
                    int slot = -1;
                    for (int t = 0; t < nt; t++)
                        if (tb[t] == v) { slot = t; break; }
                    if (slot < 0 && nt >= 16) { bad = 1; break; }
                    if (slot >= 0) {
                        tc[slot] += sgn;
                    } else {
                        tb[nt] = v; tc[nt] = sgn; nt++;
                    }
                    leaf_terms++;
                    var_leaves++;
                }
            }
            if (bad) continue;

            int64_t kconst = (rw == 4) ? (int64_t)(int32_t)(uint32_t)kacc
                                       : (int64_t)kacc;
            int nt2 = 0;
            for (int t = 0; t < nt; t++)
                if (tc[t] != 0) nt2++;
            /* Pointer bases keep coefficient 1; operand defs must precede
             * the root in layout (SSA dominance guard for reordered blocks). */
            int ptr_bad = 0;
            for (int t = 0; t < nt && !ptr_bad; t++) {
                if (tc[t] == 0) continue;
                int bd = (tb[t] >= 0 && tb[t] < nv) ? udef[tb[t]] : -1;
                if (bd >= 0 && (size_t)bd >= ri) { ptr_bad = 1; break; }
                if (bd >= 0 && tc[t] != 1) {
                    IROpcode bop = fn->insts.data[bd].op;
                    if (bop == IR_ADDR || bop == IR_GADDR || bop == IR_GADDR_TLS
                        || bop == IR_ALLOCA)
                        ptr_bad = 1;
                }
            }
            if (ptr_bad) continue;

            int merged = (var_leaves + mul_ops > nt2) || mul_ops >= 2;
            if (leaf_terms < 2 || !merged) continue;
            int pieces = nt2 + (kconst != 0);
            int new_ops = 0;
            for (int t = 0; t < nt; t++)
                if (tc[t] != 0 && tc[t] != 1) new_ops++;
            if (pieces > 0) new_ops += pieces - 1;
            else new_ops = 1;
            if (new_ops >= tree_ops + 1) continue;

            /* Emit coefficient pieces before the root, combine into it. */
            size_t cur = ri;
            IRValue pv[17];
            int np = 0;
            for (int t = 0; t < nt; t++) {
                if (tc[t] == 0) continue;
                if (tc[t] == 1) {
                    pv[np++] = tb[t];
                } else if (tc[t] == -1) {
                    IRValue nv1 = fn->next_value_id++;
                    opt_set_value_meta(fn, nv1, rw, runsgn, 0);
                    opt_slsr_insert(fn, cur++, opt_make_inst(IR_NEG, nv1, tb[t], -1, 0,
                                                            rw, runsgn, 0, rloc));
                    pv[np++] = nv1;
                } else {
                    IRValue cv = o1_insert_const(fn, tc[t], rw, runsgn, rloc, cur);
                    cur++;
                    IRValue mv = fn->next_value_id++;
                    opt_set_value_meta(fn, mv, rw, runsgn, 0);
                    opt_slsr_insert(fn, cur++, opt_make_inst(IR_MUL, mv, tb[t], cv, 0,
                                                            rw, runsgn, 0, rloc));
                    pv[np++] = mv;
                }
            }
            if (kconst != 0) {
                IRValue cv = o1_insert_const(fn, kconst, rw, runsgn, rloc, cur);
                cur++;
                pv[np++] = cv;
            }
            IRInst *rp = &fn->insts.data[cur];
            if (np == 0) {
                rp->op = IR_CONST;
                rp->a = -1; rp->b = -1; rp->c = -1; rp->d = -1;
                rp->imm = 0;
            } else if (np == 1) {
                rp->op = IR_COPY;
                rp->a = pv[0]; rp->b = -1; rp->c = -1; rp->d = -1;
                rp->imm = 0;
            } else {
                IRValue acc = pv[0];
                for (int t = 1; t < np - 1; t++) {
                    IRValue nv1 = fn->next_value_id++;
                    opt_set_value_meta(fn, nv1, rw, runsgn, 0);
                    opt_slsr_insert(fn, cur++, opt_make_inst(IR_ADD, nv1, acc, pv[t], 0,
                                                            rw, runsgn, 0, rloc));
                    acc = nv1;
                }
                rp = &fn->insts.data[cur];
                rp->op = IR_ADD;
                rp->a = acc; rp->b = pv[np - 1];
                rp->c = -1; rp->d = -1;
                rp->imm = 0;
            }
            did = 1;
            total_changed = 1;
        }
        free(use_cnt);
        free(def_cnt); free(udef); free(is_const); free(cval);
        if (!did) break;
    }
    return total_changed;
}

/* Load PRE (gcc -ftree-fre, partial redundancy): both arms of a branch
 * load the same address before anything clobbers it, so load once before
 * the branch and turn each arm load into a COPY.  Address/index values
 * must dominate the branch.  One rewrite per call. */
/* Variable bit test (gcc -fbit-tests strength form): a sole-use
 * BAND(x, 1<<k) feeding a branch/select condition becomes
 * BAND(SHR(x, k), 1) -- zero iff the bit is clear, same boolean.
 * Codegen then fuses the const mask into `test $1, %shr` after a shift
 * instead of materializing 1<<k and ANDing.  One pass rewrites all
 * candidates in decreasing index order (insertions stay valid). */
static int opt_bit_test_var(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4 || fn_has_nonlocal_cf(fn)) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_RETURN || in->op == IR_SELECT)
            && in->c >= 0 && in->c < nv)
            use_cnt[in->c]++;
        if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
            use_cnt[in->d]++;
        if (opt_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv)
            use_cnt[in->dst]++;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0
                && in->call_callee < nv)
                use_cnt[in->call_callee]++;
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv) use_cnt[av]++;
            }
        }
    }

    int changed = 0;
    for (size_t ri = fn->insts.len; ri-- > 0;) {
        IRInst *u = &fn->insts.data[ri];
        IRValue bv = -1;
        if (u->op == IR_CBR) bv = u->a;
        else if (u->op == IR_SELECT) bv = u->c;
        else continue;
        if (bv < 0 || bv >= nv || use_cnt[bv] != 1) continue;
        int bi = udef[bv];
        if (bi < 0 || def_cnt[bv] != 1 || (size_t)bi >= ri) continue;
        IRInst *band = &fn->insts.data[bi];
        if (band->op != IR_BAND || band->is_float || band->is_volatile
            || (band->width != 4 && band->width != 8))
            continue;
        int bw = band->width;
        int bunsgn = band->is_unsigned ? 1 : 0;
        SourceLoc bloc = band->loc;
        /* One operand must be SHL(1, k); the other is x. */
        IRValue shl_v = -1, xv = -1;
        const IRValue pair[2] = { band->a, band->b };
        for (int q = 0; q < 2 && shl_v < 0; q++) {
            IRValue cand = o1_peel_copy(fn, pair[q], udef, def_cnt, nv, 4);
            if (cand < 0 || cand >= nv || udef[cand] < 0
                || def_cnt[cand] != 1)
                continue;
            const IRInst *sd = &fn->insts.data[udef[cand]];
            if (sd->op != IR_SHL || sd->is_float || sd->is_volatile
                || sd->width != bw)
                continue;
            if (sd->a < 0 || sd->a >= nv || !is_const[sd->a]
                || cval[sd->a] != 1 || sd->b < 0)
                continue;
            shl_v = cand;
            xv = pair[1 - q];
        }
        if (shl_v < 0 || xv < 0) continue;
        const IRInst *sd = &fn->insts.data[udef[shl_v]];
        IRValue kv = sd->b;
        /* SHL result must be dead after this rewrite (its only use is
         * the BAND being replaced). */
        if (use_cnt[shl_v] != 1) continue;

        size_t cur = (size_t)bi;
        IRValue one_v = o1_insert_const(fn, 1, bw, bunsgn, bloc, cur);
        cur++;
        IRValue shr_v = fn->next_value_id++;
        opt_set_value_meta(fn, shr_v, bw, bunsgn, 0);
        opt_slsr_insert(fn, cur++, opt_make_inst(IR_SHR, shr_v, xv, kv, 0,
                                                 bw, bunsgn, 0, bloc));
        IRInst *nb = &fn->insts.data[cur];
        nb->a = shr_v;
        nb->b = one_v;
        changed = 1;
    }
    free(use_cnt);
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* malloc/free elimination (gcc -fmalloc-dce): a constant-size malloc
 * whose pointer never escapes (only const-offset loads/stores through
 * derived addresses and one free in the same block) becomes a stack
 * slot.  Pinned allocas reserve frame space once, so loop bodies are
 * safe.  One rewrite per rebuild. */
static int md_derived(const IRFunction *fn, const int *udef,
                      const int *def_cnt, int nv, IRValue v, IRValue mdst,
                      int depth) {
    v = o1_peel_copy(fn, v, udef, def_cnt, nv, 8);
    if (v == mdst) return 1;
    if (depth <= 0 || v < 0 || v >= nv || udef[v] < 0 || def_cnt[v] != 1)
        return 0;
    const IRInst *d = &fn->insts.data[udef[v]];
    switch (d->op) {
    case IR_ADD: case IR_SUB: case IR_SHL: case IR_MUL: case IR_ZEXT:
    case IR_SEXT: case IR_TRUNC:
        return md_derived(fn, udef, def_cnt, nv, d->a, mdst, depth - 1)
            || md_derived(fn, udef, def_cnt, nv, d->b, mdst, depth - 1);
    default:
        return 0;
    }
}

static int opt_malloc_dce(IRFunction *fn) {
    if (!fn || fn->next_value_id <= 0 || fn->insts.len < 4
        || fn_has_nonlocal_cf(fn))
        return 0;
    int total_changed = 0;
    for (int iter = 0; iter < 16; iter++) {
        int nv = fn->next_value_id;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        int *udef = xmalloc((size_t)nv * sizeof(int));
        char *is_const = xmalloc((size_t)nv);
        int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
        opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
        int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
        for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
        for (size_t b = 0; b < cfg.num; b++)
            for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
                inst_blk[i] = (int)b;

        int did = 0;
        for (size_t mi = 0; mi < fn->insts.len && !did; mi++) {
            IRInst *mc = &fn->insts.data[mi];
            if (mc->op != IR_CALL || mc->is_volatile || !mc->call_name
                || mc->call_callee >= 0 || strcmp(mc->call_name, "malloc") != 0
                || !mc->call_args || mc->call_nargs < 1
                || mc->dst < 0 || mc->dst >= nv || def_cnt[mc->dst] != 1
                || mc->width != 8)
                continue;
            IRValue szv = mc->call_args[0];
            if (szv < 0 || szv >= nv || !is_const[szv]) continue;
            int64_t sz = cval[szv];
            if (sz <= 0 || sz > 8192) continue;
            IRValue mdst = mc->dst;
            int mblk = inst_blk[mi];
            if (mblk < 0) continue;
            SourceLoc mloc = mc->loc;

            /* Classify every use of mdst-derived values. */
            int free_idx = -1, nfree = 0, bad = 0;
            for (size_t i = 0; i < fn->insts.len && !bad; i++) {
                const IRInst *in = &fn->insts.data[i];
                if ((int)i == (int)mi) continue;
                if (in->op == IR_LABEL || in->op == IR_BR
                    || in->op == IR_DBG_VALUE)
                    continue;
                /* Operand roles: check each value operand. */
                IRValue ops[4];
                int nops = 0;
                int is_free_call = (in->op == IR_CALL && in->call_name
                                    && in->call_callee < 0
                                    && strcmp(in->call_name, "free") == 0
                                    && in->call_args && in->call_nargs >= 1
                                    && md_derived(fn, udef, def_cnt, nv,
                                                  in->call_args[0], mdst, 4));
                if (in->op != IR_ADDR && in->a >= 0 && in->a < nv)
                    ops[nops++] = in->a;
                if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                    && in->b >= 0 && in->b < nv)
                    ops[nops++] = in->b;
                if ((in->op == IR_RETURN || in->op == IR_SELECT)
                    && in->c >= 0 && in->c < nv)
                    ops[nops++] = in->c;
                if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
                    ops[nops++] = in->d;
                for (int q = 0; q < nops; q++) {
                    IRValue ov = ops[q];
                    if (!md_derived(fn, udef, def_cnt, nv, ov, mdst, 4))
                        continue;
                    int is_addr_op = ((in->op == IR_LOAD_PTR
                                       || in->op == IR_STORE_PTR
                                       || in->op == IR_LOAD)
                                      && ov == in->a);
                    switch (in->op) {
                    case IR_ADD: case IR_SUB: case IR_SHL: case IR_MUL:
                    case IR_ZEXT: case IR_SEXT: case IR_TRUNC: case IR_COPY:
                        break; /* address derivation, checked at access */
                    default:
                        if (is_addr_op) {
                            MemKey mk;
                            mem_decompose_ptr(fn, udef, is_const, cval, ov, &mk);
                            IRValue base = o1_peel_copy(fn, mk.base_v, udef,
                                                        def_cnt, nv, 8);
                            int64_t aw = in->width > 0 ? in->width : 8;
                            if (mk.obj_kind != 0 || base != mdst
                                || mk.idx_v >= 0 || mk.off < 0
                                || mk.off + aw > sz)
                                bad = 1;
                        } else {
                            bad = 1;
                        }
                        break;
                    }
                    if (bad) break;
                }
                if (bad) break;
                if (in->op == IR_CALL || in->op == IR_ASM) {
                    if (in->call_callee >= 0 && in->call_callee < nv
                        && md_derived(fn, udef, def_cnt, nv, in->call_callee,
                                      mdst, 4))
                        bad = 1;
                    for (int k = 0; k < in->call_nargs; k++) {
                        IRValue av = in->call_args[k];
                        if (!md_derived(fn, udef, def_cnt, nv, av, mdst, 4))
                            continue;
                        if (is_free_call && k == 0) {
                            nfree++;
                            free_idx = (int)i;
                        } else {
                            bad = 1;
                        }
                    }
                }
            }
            if (bad || nfree != 1 || free_idx < 0) continue;
            if (inst_blk[free_idx] != mblk) continue;
            if ((size_t)free_idx < mi) continue;
            /* free's result must be unused (void in practice). */
            {
                IRValue fdst = fn->insts.data[free_idx].dst;
                if (fdst >= 0) {
                    for (size_t i = 0; i < fn->insts.len && !bad; i++) {
                        const IRInst *in = &fn->insts.data[i];
                        if ((int)i == free_idx) continue;
                        if (in->op == IR_LABEL || in->op == IR_BR
                            || in->op == IR_DBG_VALUE)
                            continue;
                        if (in->op != IR_ADDR && in->a == fdst) bad = 1;
                        if (in->op != IR_CBR && in->op != IR_CALL
                            && in->op != IR_ASM && in->b == fdst) bad = 1;
                        if ((in->op == IR_RETURN || in->op == IR_SELECT)
                            && in->c == fdst) bad = 1;
                        if (in->op == IR_RETURN && in->d == fdst) bad = 1;
                        if (in->op == IR_CALL || in->op == IR_ASM) {
                            if (in->call_callee == fdst) bad = 1;
                            for (int k = 0; k < in->call_nargs; k++)
                                if (in->call_args[k] == fdst) bad = 1;
                        }
                    }
                    if (bad) continue;
                }
            }

            /* malloc -> ALLOCA(slot) + ADDR(ptr); uses retarget to ptr. */
            IRValue slot = fn->next_value_id++;
            opt_set_value_meta(fn, slot, 1, 1, 0);
            IRValue ptrv = fn->next_value_id++;
            opt_set_value_meta(fn, ptrv, 8, 1, 0);
            IRInst *mm = &fn->insts.data[mi];
            opt_free_inst_aux(mm);
            mm->op = IR_ALLOCA;
            mm->dst = slot;
            mm->a = -1;
            mm->b = -1;
            mm->c = -1;
            mm->d = -1;
            mm->imm = 0;
            mm->width = 1;
            mm->is_unsigned = 1;
            mm->is_float = 0;
            mm->alloca_bytes = (int)sz;
            mm->call_nargs = 0;
            mm->call_callee = -1;
            opt_slsr_insert(fn, mi + 1,
                            opt_make_inst(IR_ADDR, ptrv, slot, -1, 0, 8, 1, 0,
                                          mloc));
            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_ALLOCA || in->op == IR_ADDR) continue;
                o1_replace_use_val(in, mdst, ptrv);
            }
            /* free -> CONST 0.  A void free has dst -1, which codegen
             * would spill through a bogus slot; give it a fresh unused
             * dst instead (DCE drops the CONST). */
            IRInst *fc = &fn->insts.data[free_idx + 1];
            opt_free_inst_aux(fc);
            if (fc->dst < 0) {
                fc->dst = fn->next_value_id++;
                opt_set_value_meta(fn, fc->dst, 4, 1, 0);
            }
            fc->op = IR_CONST;
            fc->a = -1;
            fc->b = -1;
            fc->c = -1;
            fc->d = -1;
            fc->imm = 0;
            fc->width = 4;
            fc->is_unsigned = 1;
            fc->is_float = 0;
            fc->call_nargs = 0;
            fc->call_callee = -1;
            did = 1;
            total_changed = 1;
        }
        free(inst_blk); free(def_cnt); free(udef); free(is_const); free(cval);
        cfg_free(&cfg);
        if (!did) break;
    }
    return total_changed;
}

static int opt_ivopts(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            char *in_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_loop, 0, cfg.num ? cfg.num : 1);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int grew = 1;
            while (grew) {
                grew = 0;
                for (size_t x = 0; x < cfg.num; x++) {
                    if (in_loop[x] || !domtree_dominates(&dt, header, (int)x))
                        continue;
                    for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++)
                        if (in_loop[cfg.blocks[x].succs[ps]]) {
                            in_loop[x] = 1; grew = 1; break;
                        }
                }
            }

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch && (size_t)pb < cfg.num && !in_loop[pb]) {
                    pre = pb; break;
                }
            }
            if (pre < 0) {
                for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                    int pb = cfg.blocks[header].preds[p];
                    if (pb != (int)latch) { pre = pb; break; }
                }
            }
            if (pre < 0) { free(in_loop); continue; }

            typedef struct {
                IRValue iv;
                size_t step_i;
                int64_t step;
                size_t init_i;
                int64_t init_val;
                int w;
                int uns;
            } O1Iv;
            O1Iv ivs[8];
            int niv = 0;

            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end && niv < 8; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] < 2 || opt_val_float(fn, cp->dst)) continue;
                IRValue phi = cp->dst;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t step = 0;
                size_t step_i = (size_t)udef[nxt];
                if (ad->a == phi && ad->b >= 0 && ad->b < nv && is_const[ad->b]
                    && cval[ad->b] != 0)
                    step = cval[ad->b];
                else if (ad->b == phi && ad->a >= 0 && ad->a < nv && is_const[ad->a]
                         && cval[ad->a] != 0)
                    step = cval[ad->a];
                else
                    continue;
                if (step < 1 || step > 4096) continue;
                if (opt_val_width(fn, phi) != 4) continue;

                size_t init_i = (size_t)-1;
                int64_t init_val = 0;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == phi && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init_i = j; init_val = cval[in->a];
                    } else if (in->op == IR_CONST && in->dst == phi) {
                        init_i = j; init_val = in->imm;
                    }
                }
                if (init_i == (size_t)-1 || init_val < 0) continue;

                ivs[niv].iv = phi;
                ivs[niv].step_i = step_i;
                ivs[niv].step = step;
                ivs[niv].init_i = init_i;
                ivs[niv].init_val = init_val;
                ivs[niv].w = 4;
                ivs[niv].uns = opt_val_unsigned(fn, phi);
                niv++;
            }
            if (niv == 0) { free(in_loop); continue; }

            /* Prefer a step-1 IV as "primary" for promote / mul_to_sec. */
            int pri = -1;
            int64_t bound = 0;
            size_t *cmp_is = NULL;
            int ncmp = 0, cmp_cap = 0;
            for (int k = 0; k < niv; k++) {
                if (ivs[k].step != 1) continue;
                int64_t b0 = 0;
                int have = 0;
                size_t *tmp = NULL;
                int nt = 0, tc = 0;
                for (size_t i = 0; i < fn->insts.len; i++) {
                    IRInst *in = &fn->insts.data[i];
                    if ((in->op != IR_LT && in->op != IR_GE) || in->is_float)
                        continue;
                    IRValue lhs = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                    if (lhs != ivs[k].iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    if (!have) { b0 = cval[in->b]; have = 1; }
                    else if (cval[in->b] != b0) continue;
                    if (nt >= tc) {
                        tc = tc ? tc * 2 : 4;
                        tmp = xrealloc(tmp, (size_t)tc * sizeof(size_t));
                    }
                    tmp[nt++] = i;
                }
                if (!have || nt == 0 || b0 <= ivs[k].init_val) {
                    free(tmp);
                    continue;
                }
                pri = k;
                bound = b0;
                cmp_is = tmp;
                ncmp = nt;
                cmp_cap = tc;
                break;
            }
            (void)cmp_cap;

            int sec = -1;
            if (pri >= 0) {
                int64_t pinit = ivs[pri].init_val;
                int puns = ivs[pri].uns;
                int pw = ivs[pri].w;
                for (int k = 0; k < niv; k++) {
                    if (k == pri || ivs[k].step < 2) continue;
                    int64_t expect;
                    if (o1_mul_overflow_bound(ivs[k].step, pinit, &expect, puns, pw))
                        continue;
                    if (ivs[k].init_val != expect) continue;
                    sec = k;
                    break;
                }
            }

            /* (1) Rewrite MUL((iv+C), A) / MUL(iv, A) via secondary. */
            if (pri >= 0 && sec >= 0) {
                IRValue piv = ivs[pri].iv;
                IRValue siv = ivs[sec].iv;
                int64_t A = ivs[sec].step;
                int puns = ivs[pri].uns;
                int pw = ivs[pri].w;
                for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
                    if (!in_loop[bi]) continue;
                    for (size_t i = cfg.blocks[bi].start;
                         i < cfg.blocks[bi].end && !changed; i++) {
                        IRInst *m = &fn->insts.data[i];
                        if (m->op != IR_MUL || m->is_float) continue;
                        if (m->dst < 0 || def_cnt[m->dst] != 1) continue;
                        IRValue other = -1;
                        if (m->b >= 0 && m->b < nv && is_const[m->b]
                            && cval[m->b] == A)
                            other = m->a;
                        else if (m->a >= 0 && m->a < nv && is_const[m->a]
                                 && cval[m->a] == A)
                            other = m->b;
                        else
                            continue;
                        IRValue base = o1_peel_copy(fn, other, udef, def_cnt, nv, 4);
                        int64_t C = 0;
                        if (base == piv) {
                            C = 0;
                        } else if (base >= 0 && base < nv && udef[base] >= 0
                                   && def_cnt[base] == 1) {
                            IRInst *ad = &fn->insts.data[udef[base]];
                            if (ad->op != IR_ADD || ad->is_float) continue;
                            if (ad->a == piv && ad->b >= 0 && ad->b < nv
                                && is_const[ad->b])
                                C = cval[ad->b];
                            else if (ad->b == piv && ad->a >= 0 && ad->a < nv
                                     && is_const[ad->a])
                                C = cval[ad->a];
                            else
                                continue;
                        } else {
                            continue;
                        }
                        int64_t off;
                        if (C >= 0) {
                            if (o1_mul_overflow_bound(A, C, &off, 1, 8)) continue;
                        } else {
                            if (o1_mul_overflow_bound(A, -C, &off, 1, 8)) continue;
                            off = -off;
                        }
                        if (off == 0) {
                            m->op = IR_COPY;
                            m->a = siv;
                            m->b = -1;
                            m->imm = 0;
                        } else {
                            IRValue kc = o1_insert_const(fn, off, pw, puns,
                                                         m->loc, i);
                            IRInst *m2 = &fn->insts.data[i + 1];
                            m2->op = IR_ADD;
                            m2->a = siv;
                            m2->b = kc;
                            m2->imm = 0;
                        }
                        changed = 1;
                    }
                }
                if (changed) {
                    free(cmp_is); free(in_loop);
                    break;
                }
            }

            /* (2) Scale any counted IV whose body uses are homogeneous
             * multiples: MUL(iv,c), ADD(iv,iv), or unsigned (iv<<s)>>t. */
            for (int cand = 0; cand < niv && !changed; cand++) {
                IRValue civ = ivs[cand].iv;
                int64_t cstep = ivs[cand].step;
                int64_t cinit = ivs[cand].init_val;
                int cuns = ivs[cand].uns;
                int cw = ivs[cand].w;
                size_t cinit_i = ivs[cand].init_i;
                size_t cstep_i = ivs[cand].step_i;

                /* Bound compares on this IV. */
                size_t *ccmp = NULL;
                int ncc = 0, ccap = 0;
                int64_t cbound = 0;
                int have_b = 0;
                for (size_t i = 0; i < fn->insts.len; i++) {
                    IRInst *in = &fn->insts.data[i];
                    if ((in->op != IR_LT && in->op != IR_GE) || in->is_float)
                        continue;
                    IRValue lhs = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                    if (lhs != civ) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    if (!have_b) { cbound = cval[in->b]; have_b = 1; }
                    else if (cval[in->b] != cbound) continue;
                    if (ncc >= ccap) {
                        ccap = ccap ? ccap * 2 : 4;
                        ccmp = xrealloc(ccmp, (size_t)ccap * sizeof(size_t));
                    }
                    ccmp[ncc++] = i;
                }
                if (!have_b || ncc == 0 || cbound <= cinit) {
                    free(ccmp);
                    continue;
                }

                enum { U_MUL = 1, U_DBL = 2, U_SHLSHR = 3 };
                typedef struct {
                    int kind;
                    size_t i0, i1;
                    int64_t coeff;
                    int64_t mask; /* for SHLSHR after scale, else 0 */
                    int sh_amt;   /* original shl amount */
                    int sr_amt;
                } O1Use;
                O1Use uses[16];
                int nuse = 0;
                char *shl_consumed = xmalloc(fn->insts.len);
                memset(shl_consumed, 0, fn->insts.len);
                int safe = 1;

                /* First pair unsigned (iv<<s)>>t with sole-use shl. */
                for (size_t i = 0; i < fn->insts.len && safe; i++) {
                    IRInst *sh = &fn->insts.data[i];
                    if (sh->op != IR_SHR || sh->is_float || !sh->is_unsigned)
                        continue;
                    if (sh->dst < 0 || def_cnt[sh->dst] != 1) continue;
                    if (sh->b < 0 || sh->b >= nv || !is_const[sh->b]) continue;
                    int64_t sr = cval[sh->b];
                    if (sr < 1 || sr > 30) continue;
                    IRValue mid = sh->a;
                    if (mid < 0 || mid >= nv || udef[mid] < 0 || def_cnt[mid] != 1)
                        continue;
                    IRInst *sl = &fn->insts.data[udef[mid]];
                    if (sl->op != IR_SHL || sl->is_float) continue;
                    if (sl->a != civ) continue;
                    if (sl->b < 0 || sl->b >= nv || !is_const[sl->b]) continue;
                    int64_t slamt = cval[sl->b];
                    if (slamt <= sr || slamt > 31) continue;
                    int64_t coeff = (int64_t)1 << (slamt - sr);
                    if (coeff < 2 || coeff > 4096) continue;
                    /* (x<<sl)>>sr = (x<<(sl-sr)) & ((1<<(32-sr))-1) on u32. */
                    int64_t mask = (1LL << (32 - sr)) - 1;
                    if (nuse >= 16) { safe = 0; break; }
                    uses[nuse].kind = U_SHLSHR;
                    uses[nuse].i0 = (size_t)udef[mid];
                    uses[nuse].i1 = i;
                    uses[nuse].coeff = coeff;
                    uses[nuse].mask = mask;
                    uses[nuse].sh_amt = (int)slamt;
                    uses[nuse].sr_amt = (int)sr;
                    nuse++;
                    shl_consumed[udef[mid]] = 1;
                    shl_consumed[i] = 1;
                }

                for (size_t i = 0; i < fn->insts.len && safe; i++) {
                    if (shl_consumed[i]) continue;
                    IRInst *in = &fn->insts.data[i];
                    if (!o1_inst_uses_val(in, civ)) continue;
                    if (i == cstep_i) continue;
                    int is_cmp = 0;
                    for (int c = 0; c < ncc; c++)
                        if (ccmp[c] == i) { is_cmp = 1; break; }
                    if (is_cmp) continue;
                    if (in->op == IR_COPY && in->a == civ) continue;

                    if (in->op == IR_MUL && !in->is_float) {
                        int64_t sc = 0;
                        if (in->a == civ && in->b >= 0 && in->b < nv
                            && is_const[in->b])
                            sc = cval[in->b];
                        else if (in->b == civ && in->a >= 0 && in->a < nv
                                 && is_const[in->a])
                            sc = cval[in->a];
                        else { safe = 0; break; }
                        if (sc < 2 || sc > 4096) { safe = 0; break; }
                        if (nuse >= 16) { safe = 0; break; }
                        uses[nuse].kind = U_MUL;
                        uses[nuse].i0 = i;
                        uses[nuse].i1 = i;
                        uses[nuse].coeff = sc;
                        uses[nuse].mask = 0;
                        nuse++;
                        continue;
                    }
                    if (in->op == IR_ADD && !in->is_float
                        && in->a == civ && in->b == civ) {
                        if (nuse >= 16) { safe = 0; break; }
                        uses[nuse].kind = U_DBL;
                        uses[nuse].i0 = i;
                        uses[nuse].i1 = i;
                        uses[nuse].coeff = 2;
                        uses[nuse].mask = 0;
                        nuse++;
                        continue;
                    }
                    if (in->op == IR_SHL && !in->is_float && in->a == civ
                        && in->b >= 0 && in->b < nv && is_const[in->b]) {
                        int64_t sa = cval[in->b];
                        if (sa < 1 || sa > 12) { safe = 0; break; }
                        int64_t sc = (int64_t)1 << sa;
                        if (nuse >= 16) { safe = 0; break; }
                        uses[nuse].kind = U_MUL; /* treat as mul by 2^sa */
                        uses[nuse].i0 = i;
                        uses[nuse].i1 = i;
                        uses[nuse].coeff = sc;
                        uses[nuse].mask = 0;
                        /* reuse MUL rewrite path via converting SHL→MUL later */
                        nuse++;
                        continue;
                    }
                    safe = 0;
                }
                free(shl_consumed);

                if (!safe || nuse == 0) {
                    free(ccmp);
                    continue;
                }

                int64_t G = uses[0].coeff;
                for (int u = 1; u < nuse; u++)
                    G = o1_igcd(G, uses[u].coeff);
                if (G < 2) {
                    free(ccmp);
                    continue;
                }
                for (int u = 0; u < nuse; u++)
                    if (uses[u].coeff % G != 0) {
                        G = 0; break;
                    }
                if (G < 2) {
                    free(ccmp);
                    continue;
                }

                int64_t new_step, new_init, new_bound;
                if (o1_mul_overflow_bound(cstep, G, &new_step, cuns, cw)
                    || o1_mul_overflow_bound(cinit, G, &new_init, cuns, cw)
                    || o1_mul_overflow_bound(cbound, G, &new_bound, cuns, cw)
                    || new_bound <= new_init || new_step < 2 || new_step > 65536) {
                    free(ccmp);
                    continue;
                }

                /* Apply: step, init, bound, then rewrite uses high→low. */
                IRInst *step_ad = &fn->insts.data[cstep_i];
                IRValue kc_step = o1_insert_const(fn, new_step, cw, cuns,
                                                  step_ad->loc, cstep_i);
                size_t sh = cstep_i;
                cstep_i++;
                if (cinit_i >= sh) cinit_i++;
                for (int c = 0; c < ncc; c++)
                    if (ccmp[c] >= sh) ccmp[c]++;
                for (int u = 0; u < nuse; u++) {
                    if (uses[u].i0 >= sh) uses[u].i0++;
                    if (uses[u].i1 >= sh) uses[u].i1++;
                }
                step_ad = &fn->insts.data[cstep_i];
                if (step_ad->op == IR_ADD) {
                    if (step_ad->a == civ) step_ad->b = kc_step;
                    else if (step_ad->b == civ) step_ad->a = kc_step;
                }

                if (new_init != cinit) {
                    IRValue kc_init = o1_insert_const(fn, new_init, cw, cuns,
                                                      fn->loc, cinit_i);
                    sh = cinit_i;
                    cinit_i++;
                    for (int c = 0; c < ncc; c++)
                        if (ccmp[c] >= sh) ccmp[c]++;
                    for (int u = 0; u < nuse; u++) {
                        if (uses[u].i0 >= sh) uses[u].i0++;
                        if (uses[u].i1 >= sh) uses[u].i1++;
                    }
                    IRInst *init_ins = &fn->insts.data[cinit_i];
                    if (init_ins->op == IR_COPY && init_ins->dst == civ)
                        init_ins->a = kc_init;
                    else if (init_ins->op == IR_CONST && init_ins->dst == civ)
                        init_ins->imm = new_init;
                }

                size_t first_cmp = ccmp[0];
                for (int c = 1; c < ncc; c++)
                    if (ccmp[c] < first_cmp) first_cmp = ccmp[c];
                IRValue kc_bound = o1_insert_const(fn, new_bound, cw, cuns,
                                                   fn->loc, first_cmp);
                sh = first_cmp;
                for (int c = 0; c < ncc; c++)
                    if (ccmp[c] >= sh) ccmp[c]++;
                for (int u = 0; u < nuse; u++) {
                    if (uses[u].i0 >= sh) uses[u].i0++;
                    if (uses[u].i1 >= sh) uses[u].i1++;
                }
                for (int c = 0; c < ncc; c++) {
                    IRInst *cp = &fn->insts.data[ccmp[c]];
                    if (cp->op == IR_LT || cp->op == IR_GE)
                        cp->b = kc_bound;
                }

                /* Rewrite uses from high index to low. */
                for (int a = 0; a < nuse; a++) {
                    for (int b = a + 1; b < nuse; b++) {
                        size_t ka = uses[a].i0 > uses[a].i1 ? uses[a].i0 : uses[a].i1;
                        size_t kb = uses[b].i0 > uses[b].i1 ? uses[b].i0 : uses[b].i1;
                        if (kb > ka) {
                            O1Use tmp = uses[a];
                            uses[a] = uses[b];
                            uses[b] = tmp;
                        }
                    }
                }
                for (int u = 0; u < nuse; u++) {
                    int64_t nc = uses[u].coeff / G;
                    if (uses[u].kind == U_DBL || (uses[u].kind == U_MUL && nc == 1
                        && fn->insts.data[uses[u].i0].op != IR_SHL)) {
                        IRInst *mu = &fn->insts.data[uses[u].i0];
                        if (mu->op == IR_MUL || mu->op == IR_ADD) {
                            mu->op = IR_COPY;
                            mu->a = civ;
                            mu->b = -1;
                            mu->imm = 0;
                        }
                    } else if (uses[u].kind == U_MUL) {
                        IRInst *mu = &fn->insts.data[uses[u].i0];
                        if (mu->op == IR_SHL) {
                            /* Was shl by log2(coeff); now need mul/shl by nc. */
                            if (nc == 1) {
                                mu->op = IR_COPY;
                                mu->a = civ;
                                mu->b = -1;
                                mu->imm = 0;
                            } else if ((nc & (nc - 1)) == 0) {
                                int lg = 0;
                                int64_t t = nc;
                                while (t > 1) { t >>= 1; lg++; }
                                IRValue kc = o1_insert_const(fn, lg, cw, cuns,
                                                             mu->loc, uses[u].i0);
                                IRInst *m2 = &fn->insts.data[uses[u].i0 + 1];
                                m2->b = kc;
                                /* shift later use indices for this insert */
                                for (int v = u + 1; v < nuse; v++) {
                                    if (uses[v].i0 >= uses[u].i0) uses[v].i0++;
                                    if (uses[v].i1 >= uses[u].i0) uses[v].i1++;
                                }
                            } else {
                                IRValue kc = o1_insert_const(fn, nc, cw, cuns,
                                                             mu->loc, uses[u].i0);
                                IRInst *m2 = &fn->insts.data[uses[u].i0 + 1];
                                m2->op = IR_MUL;
                                m2->a = civ;
                                m2->b = kc;
                                m2->imm = 0;
                                for (int v = u + 1; v < nuse; v++) {
                                    if (uses[v].i0 >= uses[u].i0) uses[v].i0++;
                                    if (uses[v].i1 >= uses[u].i0) uses[v].i1++;
                                }
                            }
                        } else if (mu->op == IR_MUL) {
                            if (nc == 1) {
                                mu->op = IR_COPY;
                                mu->a = civ;
                                mu->b = -1;
                                mu->imm = 0;
                            } else {
                                IRValue kc = o1_insert_const(fn, nc, cw, cuns,
                                                             mu->loc, uses[u].i0);
                                IRInst *m2 = &fn->insts.data[uses[u].i0 + 1];
                                if (m2->a == civ) m2->b = kc;
                                else if (m2->b == civ) m2->a = kc;
                                for (int v = u + 1; v < nuse; v++) {
                                    if (uses[v].i0 >= uses[u].i0) uses[v].i0++;
                                    if (uses[v].i1 >= uses[u].i0) uses[v].i1++;
                                }
                            }
                        }
                    } else if (uses[u].kind == U_SHLSHR) {
                        /* Replace shl with BAND iv, mask; neutralize shr. */
                        size_t si = uses[u].i0;
                        size_t ri = uses[u].i1;
                        IRValue kc = o1_insert_const(fn, uses[u].mask, cw, 1,
                                                     fn->insts.data[si].loc, si);
                        /* si is CONST, shl at si+1; ri shifted +1 */
                        ri++;
                        IRInst *sl = &fn->insts.data[si + 1];
                        sl->op = IR_BAND;
                        sl->a = civ;
                        sl->b = kc;
                        sl->imm = 0;
                        sl->is_unsigned = 1;
                        IRInst *sr = &fn->insts.data[ri];
                        /* shr mid >> k → COPY mid (mid already masked iv) */
                        if (sr->op == IR_SHR) {
                            sr->op = IR_COPY;
                            sr->b = -1;
                            sr->imm = 0;
                        }
                        for (int v = u + 1; v < nuse; v++) {
                            if (uses[v].i0 >= si) uses[v].i0++;
                            if (uses[v].i1 >= si) uses[v].i1++;
                        }
                    }
                }
                changed = 1;
                free(ccmp);
                free(cmp_is);
                free(in_loop);
                break;
            }
            if (changed) break;

            /* (2b) Skip IV bias of `(iv + x) + C`.  gcc -O1 keeps the trip
             * IV at 0..N and emits `lea C(%acc,%iv,1)` instead. */

            /* (3) Promote secondary; optional +C bias. */
            if (!changed && pri >= 0 && sec >= 0 && cmp_is) {
                IRValue piv = ivs[pri].iv;
                IRValue siv = ivs[sec].iv;
                int64_t A = ivs[sec].step;
                int64_t sinit = ivs[sec].init_val;
                size_t sinit_i = ivs[sec].init_i;
                int puns = ivs[pri].uns;
                int pw = ivs[pri].w;
                int safe = 1;
                for (size_t i = 0; i < fn->insts.len && safe; i++) {
                    IRInst *in = &fn->insts.data[i];
                    if (!o1_inst_uses_val(in, piv)) continue;
                    if (i == ivs[pri].step_i) continue;
                    int is_cmp = 0;
                    for (int c = 0; c < ncmp; c++)
                        if (cmp_is[c] == i) { is_cmp = 1; break; }
                    if (is_cmp) continue;
                    if (in->op == IR_COPY && in->a == piv) continue;
                    safe = 0;
                }
                int64_t new_bound = 0;
                if (safe
                    && !o1_mul_overflow_bound(A, bound, &new_bound, puns, pw)
                    && new_bound > sinit) {
                    size_t *add_is = NULL;
                    int64_t *add_cs = NULL;
                    int nadd = 0, acap = 0;
                    size_t bias_i = (size_t)-1;
                    int64_t bias_c = 0;
                    int has_bare = 0;
                    int promote_ok = 1;

                    for (size_t i = 0; i < fn->insts.len && promote_ok; i++) {
                        IRInst *in = &fn->insts.data[i];
                        if (!o1_inst_uses_val(in, siv)) continue;
                        if (i == ivs[sec].step_i) continue;
                        if (in->op == IR_COPY && in->a == siv) continue;

                        if (in->op == IR_ADD && !in->is_float
                            && in->dst >= 0 && def_cnt[in->dst] == 1) {
                            int64_t c = 0;
                            int ok = 0;
                            if (in->a == siv && in->b >= 0 && in->b < nv
                                && is_const[in->b]) {
                                c = cval[in->b]; ok = 1;
                            } else if (in->b == siv && in->a >= 0 && in->a < nv
                                       && is_const[in->a]) {
                                c = cval[in->a]; ok = 1;
                            }
                            if (ok && c != 0) {
                                if (nadd >= acap) {
                                    acap = acap ? acap * 2 : 4;
                                    add_is = xrealloc(add_is,
                                        (size_t)acap * sizeof(size_t));
                                    add_cs = xrealloc(add_cs,
                                        (size_t)acap * sizeof(int64_t));
                                }
                                add_is[nadd] = i;
                                add_cs[nadd] = c;
                                if (bias_i == (size_t)-1 || c > bias_c) {
                                    bias_i = i;
                                    bias_c = c;
                                }
                                nadd++;
                                continue;
                            }
                        }
                        if (in->op == IR_ADD || in->op == IR_SUB
                            || in->op == IR_BXOR || in->op == IR_BAND
                            || in->op == IR_BOR || in->op == IR_MUL
                            || in->op == IR_EQ || in->op == IR_NE
                            || in->op == IR_LT || in->op == IR_LE
                            || in->op == IR_GT || in->op == IR_GE) {
                            has_bare = 1;
                            continue;
                        }
                        promote_ok = 0;
                    }

                    if (!promote_ok) {
                        free(add_is); free(add_cs);
                        free(cmp_is); free(in_loop);
                        continue;
                    }

                    int do_bias = (!has_bare && nadd > 0 && bias_c != 0
                                   && bias_i != (size_t)-1);
                    int64_t final_init = sinit;
                    int64_t final_bound = new_bound;
                    if (do_bias) {
                        int64_t bi2, bb2;
                        if (__builtin_add_overflow(sinit, bias_c, &bi2)
                            || __builtin_add_overflow(new_bound, bias_c, &bb2)
                            || bi2 < 0 || bb2 <= bi2) {
                            do_bias = 0;
                        } else if (puns) {
                            if ((uint64_t)bi2 > 0xffffffffULL
                                || (uint64_t)bb2 > 0xffffffffULL)
                                do_bias = 0;
                        } else if (bi2 > 0x7fffffffLL || bb2 > 0x7fffffffLL) {
                            do_bias = 0;
                        }
                        if (do_bias) {
                            final_init = bi2;
                            final_bound = bb2;
                        } else {
                            bias_c = 0;
                            bias_i = (size_t)-1;
                        }
                    }

                    size_t first_cmp = cmp_is[0];
                    for (int c = 1; c < ncmp; c++)
                        if (cmp_is[c] < first_cmp) first_cmp = cmp_is[c];
                    IRValue kc_bound = o1_insert_const(fn, final_bound, pw, puns,
                                                       fn->loc, first_cmp);
                    size_t sh = first_cmp;
                    for (int c = 0; c < ncmp; c++)
                        if (cmp_is[c] >= sh) cmp_is[c]++;
                    if (bias_i != (size_t)-1 && bias_i >= sh) bias_i++;
                    if (sinit_i >= sh) sinit_i++;
                    for (int a = 0; a < nadd; a++)
                        if (add_is[a] >= sh) add_is[a]++;

                    for (int c = 0; c < ncmp; c++) {
                        IRInst *cp = &fn->insts.data[cmp_is[c]];
                        if (cp->op == IR_LT || cp->op == IR_GE) {
                            cp->a = siv;
                            cp->b = kc_bound;
                        }
                    }

                    if (final_init != sinit) {
                        IRValue kc_init = o1_insert_const(fn, final_init, pw,
                                                          puns, fn->loc,
                                                          sinit_i);
                        sh = sinit_i;
                        sinit_i++;
                        if (bias_i != (size_t)-1 && bias_i >= sh) bias_i++;
                        for (int a = 0; a < nadd; a++)
                            if (add_is[a] >= sh) add_is[a]++;
                        IRInst *init_ins = &fn->insts.data[sinit_i];
                        if (init_ins->op == IR_COPY && init_ins->dst == siv)
                            init_ins->a = kc_init;
                        else if (init_ins->op == IR_CONST
                                 && init_ins->dst == siv)
                            init_ins->imm = final_init;
                    }

                    if (do_bias) {
                        for (int a = 0; a < nadd; a++) {
                            for (int b = a + 1; b < nadd; b++) {
                                if (add_is[b] > add_is[a]) {
                                    size_t ti = add_is[a]; add_is[a] = add_is[b];
                                    add_is[b] = ti;
                                    int64_t tc = add_cs[a]; add_cs[a] = add_cs[b];
                                    add_cs[b] = tc;
                                }
                            }
                        }
                        for (int a = 0; a < nadd; a++) {
                            size_t ai = add_is[a];
                            IRInst *ad = &fn->insts.data[ai];
                            if (ad->op != IR_ADD) continue;
                            if (add_cs[a] == bias_c) {
                                ad->op = IR_COPY;
                                ad->a = siv;
                                ad->b = -1;
                                ad->imm = 0;
                            } else {
                                int64_t nc = add_cs[a] - bias_c;
                                IRValue kc = o1_insert_const(fn, nc, pw, puns,
                                                             ad->loc, ai);
                                IRInst *ad2 = &fn->insts.data[ai + 1];
                                if (ad2->a == siv) ad2->b = kc;
                                else if (ad2->b == siv) ad2->a = kc;
                            }
                        }
                    }
                    changed = 1;
                    free(add_is); free(add_cs);
                    free(cmp_is);
                    free(in_loop);
                    break;
                }
            }

            free(cmp_is);
            free(in_loop);
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}


/* LFTR: when a counted IV is known to hit Bound exactly, rewrite
 * `iv < Bound` to `iv != Bound` so codegen can emit jne (gcc -O1). */
static int opt_lftr(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            /* The LT->NE rewrite is only sound for the loop exit test in
             * the header.  A mid-loop guard on the same IV (e.g.
             * `if (i < 16) arr[i] = i;` inside `for (...; i < n; i++)`)
             * must not become `i != 16`.  Require an exit successor
             * (one not dominated by the header) so this header really
             * controls loop exit. */
            int has_exit = 0;
            for (size_t si = 0; si < cfg.blocks[header].num_succs; si++) {
                int succ = cfg.blocks[header].succs[si];
                if (succ != header && !domtree_dominates(&dt, header, succ))
                    has_exit = 1;
            }
            if (!has_exit) continue;

            /* The LT must be the compare feeding the header block's
             * terminating CBR (the exit test).  A header block merged
             * with the body start can also contain inner guard compares
             * (`(i < 32) ? tab[i] : 0`) whose CBRs are not exits. */
            int hdr_cmp = -1;
            {
                const CFGBlock *hb = &cfg.blocks[header];
                size_t ti = hb->end;
                while (ti > hb->start
                       && fn->insts.data[ti - 1].op == IR_DBG_VALUE)
                    ti--;
                if (ti > hb->start) {
                    const IRInst *term = &fn->insts.data[ti - 1];
                    if (term->op == IR_CBR && term->a >= 0 && term->a < nv
                        && udef[term->a] >= 0)
                        hdr_cmp = udef[term->a];
                }
            }
            if (hdr_cmp < 0) continue;

            /* Try every latch IV until one owns an exact-trip LT. */
            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end && !changed; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] < 2 || opt_val_float(fn, cp->dst)) continue;
                if (opt_val_width(fn, cp->dst) != 4) continue;
                IRValue iv = cp->dst;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t step = 0;
                if (ad->a == iv && ad->b >= 0 && ad->b < nv && is_const[ad->b]
                    && cval[ad->b] > 0 && cval[ad->b] <= 65536)
                    step = cval[ad->b];
                else if (ad->b == iv && ad->a >= 0 && ad->a < nv && is_const[ad->a]
                         && cval[ad->a] > 0 && cval[ad->a] <= 65536)
                    step = cval[ad->a];
                else
                    continue;
                if (step < 1) continue;

                int64_t init = -1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == iv && in->a >= 0
                        && in->a < nv && is_const[in->a])
                        init = cval[in->a];
                    else if (in->op == IR_CONST && in->dst == iv)
                        init = in->imm;
                }
                if (init < 0) continue;

                int uns = opt_val_unsigned(fn, iv);
                for (size_t ci = cfg.blocks[header].start;
                     ci < cfg.blocks[header].end; ci++) {
                    if ((int)ci != hdr_cmp) continue;
                    IRInst *in = &fn->insts.data[ci];
                    if (in->op != IR_LT || in->is_float) continue;
                    IRValue lhs = in->a;
                    int peel = 0;
                    while (lhs >= 0 && lhs < nv && lhs != iv && peel++ < 4
                           && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                        const IRInst *d = &fn->insts.data[udef[lhs]];
                        if (d->op != IR_COPY) break;
                        lhs = d->a;
                    }
                    if (lhs != iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    int64_t bound = cval[in->b];
                    if (bound <= init) continue;
                    if ((bound - init) % step != 0) continue;
                    if (uns) {
                        if ((uint64_t)bound > 0xffffffffULL) continue;
                    } else if (bound > 0x7fffffffLL) {
                        continue;
                    }
                    int linked = 0;
                    for (size_t j = ci + 1;
                         j < cfg.blocks[header].end && j < ci + 6; j++) {
                        IRInst *cbr = &fn->insts.data[j];
                        if (cbr->op != IR_CBR || cbr->a != in->dst) continue;
                        linked = 1;
                        break;
                    }
                    if (!linked) continue;
                    in->op = IR_NE;
                    changed = 1;
                    break;
                }
            }
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}


/* Fold `t = iv + C` into a secondary IV's init when every non-chain use of
 * iv is that add (same C).  Turns i*3 (init 0) + 1 into init-1 step-3, matching
 * gcc -O1 on aggregates lowered to `i*K+C`. */
static int opt_iv_absorb_offset(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_SELECT) && in->c >= 0 && in->c < nv)
            use_cnt[in->c]++;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                use_cnt[in->call_callee]++;
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue av = in->call_args[k];
                if (av >= 0 && av < nv) use_cnt[av]++;
            }
        }
    }

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end && !changed; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_float(fn, cp->dst)) continue;
                if (opt_val_width(fn, cp->dst) != 4) continue;
                IRValue iv = cp->dst;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t step = 0;
                if (ad->a == iv && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    step = cval[ad->b];
                else if (ad->b == iv && ad->a >= 0 && ad->a < nv && is_const[ad->a])
                    step = cval[ad->a];
                else
                    continue;
                if (step < 2 || step > 65536) continue; /* secondary IV only */

                /* Init const in preheader. */
                int64_t init = -1;
                int init_i = -1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == iv && in->a >= 0
                        && in->a < nv && is_const[in->a] && def_cnt[in->a] == 1
                        && udef[in->a] >= 0) {
                        init = cval[in->a];
                        init_i = udef[in->a];
                    } else if (in->op == IR_CONST && in->dst == iv) {
                        init = in->imm;
                        init_i = (int)j;
                    }
                }
                if (init_i < 0 || init < 0) continue;

                /* Non-chain uses must all be ADD(iv, C)/ADD(C, iv) with one C. */
                int64_t C = 0;
                int have_C = 0;
                int ok = 1;
                size_t add_is[8];
                int nadd = 0;
                for (size_t ui = 0; ui < fn->insts.len && ok; ui++) {
                    IRInst *in = &fn->insts.data[ui];
                    if (!o1_inst_uses_val(in, iv)) continue;
                    if ((size_t)udef[nxt] == ui) continue; /* step add */
                    if (in->op == IR_COPY && in->dst == iv) continue; /* phi */
                    if (in->op != IR_ADD || in->is_float) { ok = 0; break; }
                    int64_t c = 0;
                    int hit = 0;
                    if (in->a == iv && in->b >= 0 && in->b < nv && is_const[in->b]) {
                        c = cval[in->b]; hit = 1;
                    } else if (in->b == iv && in->a >= 0 && in->a < nv
                               && is_const[in->a]) {
                        c = cval[in->a]; hit = 1;
                    }
                    if (!hit || c == 0) { ok = 0; break; }
                    if (!have_C) { C = c; have_C = 1; }
                    else if (C != c) { ok = 0; break; }
                    if (nadd < 8) add_is[nadd++] = ui;
                    else ok = 0;
                }
                if (!ok || !have_C || nadd < 1) continue;
                if (init > INT64_MAX - C) continue;

                /* Bump init; replace each ADD(iv,C) with COPY from iv. */
                IRInst *init_ins = &fn->insts.data[init_i];
                if (init_ins->op == IR_CONST)
                    init_ins->imm = init + C;
                else if (init_ins->op == IR_COPY && init_ins->a >= 0
                         && udef[init_ins->a] >= 0
                         && fn->insts.data[udef[init_ins->a]].op == IR_CONST) {
                    fn->insts.data[udef[init_ins->a]].imm = init + C;
                    cval[init_ins->a] = init + C;
                } else
                    continue;

                for (int ai = 0; ai < nadd; ai++) {
                    IRInst *in = &fn->insts.data[add_is[ai]];
                    IRValue dst = in->dst;
                    *in = opt_make_inst(IR_COPY, dst, iv, -1, 0,
                                        in->width, in->is_unsigned, 0, in->loc);
                }
                changed = 1;
            }
        }
    }

    free(use_cnt);
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}


/* Promote `STORE/LOAD_PTR *(GADDR + zext/sext(iv)*scale)` to a pointer IV
 * with step `scale` (gcc -fivopts).  Scales 1/4/8; scale 1 also matches
 * ADD(GADDR, EXT(iv)) with no MUL.  Only when the scaled index feeds a
 * single address ADD used solely by memory ops — keeps SIB forms elsewhere. */
static int iv_ptr_uses(const IRInst *in, IRValue v) {
    if (!in || v < 0) return 0;
    if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE) return 0;
    if (in->op != IR_ADDR && in->a == v) return 1;
    if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == v)
        return 1;
    if ((in->op == IR_SELECT || in->op == IR_RETURN) && in->c == v) return 1;
    if (in->op == IR_CALL || in->op == IR_ASM) {
        if (in->op == IR_CALL && in->call_callee == v) return 1;
        for (int k = 0; k < in->call_nargs; k++)
            if (in->call_args[k] == v) return 1;
    }
    return 0;
}

static int opt_iv_to_pointer(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;
            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            /* Mark loop blocks. */
            char *in_loop = xmalloc(cfg.num);
            memset(in_loop, 0, cfg.num);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int *stk = xmalloc(cfg.num * sizeof(int));
            size_t sp = 0;
            stk[sp++] = (int)latch;
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int pr = cfg.blocks[cur].preds[pi];
                    if (pr < 0 || (size_t)pr >= cfg.num || in_loop[pr]) continue;
                    if (pr == pre) continue;
                    in_loop[pr] = 1;
                    stk[sp++] = pr;
                }
            }
            free(stk);

            /* Primary IV: step +1, init const >= 0. */
            IRValue piv = -1;
            IRValue piv_nxt = -1;
            size_t piv_copy = (size_t)-1, piv_add = (size_t)-1, piv_init_i = (size_t)-1;
            int64_t piv_init = -1;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_width(fn, cp->dst) != 4) continue;
                if (opt_val_float(fn, cp->dst)) continue;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t st = 0;
                if (ad->a == cp->dst && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    st = cval[ad->b];
                else if (ad->b == cp->dst && ad->a >= 0 && ad->a < nv && is_const[ad->a])
                    st = cval[ad->a];
                else continue;
                if (st != 1) continue;
                int64_t init = -1;
                size_t init_i = (size_t)-1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == cp->dst && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init = cval[in->a]; init_i = j;
                    } else if (in->op == IR_CONST && in->dst == cp->dst) {
                        init = in->imm; init_i = j;
                    }
                }
                if (init < 0 || init_i == (size_t)-1) continue;
                piv = cp->dst;
                piv_nxt = nxt;
                piv_copy = i;
                piv_add = (size_t)udef[nxt];
                piv_init = init;
                piv_init_i = init_i;
                break;
            }
            if (piv < 0) { free(in_loop); continue; }
            (void)piv_nxt; (void)piv_copy; (void)piv_add; (void)piv_init_i;

            /* Find ADD(base, MUL(EXT(piv), 1|4|8)) or ADD(base, EXT(piv))
             * (byte arrays: scale 1, often no MUL) used only by LOAD/STORE_PTR. */
            for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ai = cfg.blocks[bi].start; ai < cfg.blocks[bi].end; ai++) {
                    IRInst *ad = &fn->insts.data[ai];
                    if (ad->op != IR_ADD || ad->is_float || ad->width != 8) continue;
                    if (ad->dst < 0 || ad->dst >= nv || def_cnt[ad->dst] != 1) continue;
                    IRValue base = -1, off = -1;
                    if (ad->a >= 0 && ad->b >= 0) {
                        /* Prefer identifying scaled index as off. */
                        for (int side = 0; side < 2; side++) {
                            IRValue cand = side ? ad->b : ad->a;
                            IRValue oth = side ? ad->a : ad->b;
                            if (cand < 0 || cand >= nv || udef[cand] < 0) continue;
                            IRInst *m = &fn->insts.data[udef[cand]];
                            int64_t scale = 0;
                            IRValue idx = -1;
                            IRInst *ex = NULL;
                            if (m->op == IR_MUL && m->width == 8 && def_cnt[cand] == 1) {
                                if (m->b >= 0 && m->b < nv && is_const[m->b]
                                    && (cval[m->b] == 1 || cval[m->b] == 4
                                        || cval[m->b] == 8)) {
                                    scale = cval[m->b]; idx = m->a;
                                } else if (m->a >= 0 && m->a < nv && is_const[m->a]
                                           && (cval[m->a] == 1 || cval[m->a] == 4
                                               || cval[m->a] == 8)) {
                                    scale = cval[m->a]; idx = m->b;
                                } else continue;
                                if (idx < 0 || idx >= nv || udef[idx] < 0) continue;
                                ex = &fn->insts.data[udef[idx]];
                            } else if ((m->op == IR_SEXT || m->op == IR_ZEXT)
                                       && m->imm == 4 && m->width == 8
                                       && def_cnt[cand] == 1) {
                                /* ADD(gaddr, EXT(iv)) — byte element, scale 1. */
                                scale = 1;
                                idx = cand;
                                ex = m;
                            } else continue;
                            if (!ex || (ex->op != IR_SEXT && ex->op != IR_ZEXT)
                                || ex->imm != 4 || ex->width != 8) continue;
                            IRValue ix = ex->a;
                            for (int hop = 0; hop < 3 && ix >= 0 && ix < nv
                                 && udef[ix] >= 0 && def_cnt[ix] == 1; hop++) {
                                IRInst *c = &fn->insts.data[udef[ix]];
                                if (c->op != IR_COPY) break;
                                ix = c->a;
                            }
                            if (ix != piv) continue;
                            /* mem-only uses of address: LOAD/STORE, or
                             * ADD(addr, const) whose result is itself only
                             * used by LOAD/STORE (struct field at base+k). */
                            int mem_only = 1, nmem = 0;
                            for (size_t ui = 0; ui < fn->insts.len; ui++) {
                                IRInst *u = &fn->insts.data[ui];
                                if (!iv_ptr_uses(u, ad->dst)) continue;
                                if (u->op == IR_LOAD_PTR || u->op == IR_STORE_PTR) {
                                    nmem++;
                                    continue;
                                }
                                if (u->op == IR_ADD && !u->is_float && u->width == 8
                                    && u->dst >= 0 && u->dst < nv
                                    && def_cnt[u->dst] == 1) {
                                    int64_t disp = 0;
                                    int ok_disp = 0;
                                    if (u->a == ad->dst && u->b >= 0 && u->b < nv
                                        && is_const[u->b]) {
                                        disp = cval[u->b]; ok_disp = 1;
                                    } else if (u->b == ad->dst && u->a >= 0
                                               && u->a < nv && is_const[u->a]) {
                                        disp = cval[u->a]; ok_disp = 1;
                                    }
                                    if (ok_disp && disp >= 0 && disp <= 4096) {
                                        int child_ok = 1, cn = 0;
                                        for (size_t uj = 0; uj < fn->insts.len; uj++) {
                                            IRInst *w = &fn->insts.data[uj];
                                            if (!iv_ptr_uses(w, u->dst)) continue;
                                            if (w->op != IR_LOAD_PTR
                                                && w->op != IR_STORE_PTR) {
                                                child_ok = 0; break;
                                            }
                                            cn++;
                                        }
                                        if (child_ok && cn >= 1) {
                                            nmem += cn;
                                            continue;
                                        }
                                    }
                                }
                                mem_only = 0; break;
                            }
                            if (!mem_only || nmem < 1) continue;
                            /* Only global-array bases for now: arbitrary
                             * pointer bases in the compiler itself were
                             * miscompiled when this fire was wider. */
                            if (oth < 0 || oth >= nv || udef[oth] < 0) continue;
                            {
                                IRInst *bd0 = &fn->insts.data[udef[oth]];
                                if (bd0->op != IR_GADDR || !bd0->call_name)
                                    continue;
                            }
                            base = oth;
                            off = cand;
                            /* Build pointer IV. */
                            SourceLoc loc = ad->loc;
                            IRValue phi_p = fn->next_value_id++;
                            IRValue e0 = fn->next_value_id++;
                            IRValue c_sc = fn->next_value_id++;
                            IRValue mul0 = fn->next_value_id++;
                            IRValue addr0 = fn->next_value_id++;
                            IRValue c_inc = fn->next_value_id++;
                            IRValue pnext = fn->next_value_id++;
                            opt_set_value_meta(fn, phi_p, 8, 1, 0);
                            opt_set_value_meta(fn, e0, 8, 1, 0);
                            opt_set_value_meta(fn, c_sc, 8, 1, 0);
                            opt_set_value_meta(fn, mul0, 8, 1, 0);
                            opt_set_value_meta(fn, addr0, 8, 1, 0);
                            opt_set_value_meta(fn, c_inc, 8, 1, 0);
                            opt_set_value_meta(fn, pnext, 8, 1, 0);

                            /* Resolve init value SSA for piv. */
                            IRValue init_v = -1;
                            for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                                IRInst *in = &fn->insts.data[j];
                                if (in->op == IR_COPY && in->dst == piv && in->a >= 0)
                                    init_v = in->a;
                                else if (in->op == IR_CONST && in->dst == piv)
                                    init_v = piv;
                            }
                            if (init_v < 0) continue;

                            IROpcode xo = (ex->op == IR_ZEXT) ? IR_ZEXT : IR_SEXT;
                            IRInstArray out;
                            out.cap = fn->insts.len + 16;
                            out.len = 0;
                            out.data = xmalloc(out.cap * sizeof(IRInst));

                            for (size_t j = 0; j < fn->insts.len; j++) {
                                if (j == piv_init_i) {
                                    opt_push_inst(&out, fn->insts.data[j]);
                                    /* Reuse dominating &global; only remat a
                                     * fresh GADDR when the base is defined
                                     * inside this loop (gcc ivsr keeps one lea). */
                                    IRValue buse = base;
                                    if (base >= 0 && base < nv && udef[base] >= 0) {
                                        IRInst *bd = &fn->insts.data[udef[base]];
                                        if (bd->op == IR_GADDR && bd->call_name) {
                                            int db = -1;
                                            for (size_t bbi = 0; bbi < cfg.num; bbi++) {
                                                if ((size_t)udef[base] >= cfg.blocks[bbi].start
                                                    && (size_t)udef[base] < cfg.blocks[bbi].end) {
                                                    db = (int)bbi;
                                                    break;
                                                }
                                            }
                                            if (db >= 0 && in_loop[db]) {
                                                IRValue gb = fn->next_value_id++;
                                                opt_set_value_meta(fn, gb, 8, 1, 0);
                                                IRInst g = opt_make_inst(IR_GADDR, gb, -1, -1,
                                                                         0, 8, 1, 0, loc);
                                                g.call_name = xstrdup(bd->call_name);
                                                opt_push_inst(&out, g);
                                                buse = gb;
                                            }
                                        }
                                    }
                                    IRValue ivsrc = init_v;
                                    if (init_v == piv) {
                                        /* CONST defined as piv itself — use imm. */
                                        IRValue ic = fn->next_value_id++;
                                        opt_set_value_meta(fn, ic, 4, opt_val_unsigned(fn, piv), 0);
                                        opt_push_inst(&out, opt_make_inst(IR_CONST, ic, -1, -1,
                                            piv_init, 4, opt_val_unsigned(fn, piv), 0, loc));
                                        ivsrc = ic;
                                    }
                                    opt_push_inst(&out, opt_make_inst(xo, e0, ivsrc, -1, 4,
                                                                      8, (xo == IR_ZEXT), 0, loc));
                                    if (scale == 1) {
                                        /* Byte GEP: &arr[i] = gaddr + zext(i). */
                                        opt_push_inst(&out, opt_make_inst(IR_ADD, addr0, buse, e0, 0,
                                                                          8, 1, 0, loc));
                                    } else {
                                        opt_push_inst(&out, opt_make_inst(IR_CONST, c_sc, -1, -1,
                                                                          scale, 8, 1, 0, loc));
                                        opt_push_inst(&out, opt_make_inst(IR_MUL, mul0, e0, c_sc, 0,
                                                                          8, 1, 0, loc));
                                        opt_push_inst(&out, opt_make_inst(IR_ADD, addr0, buse, mul0, 0,
                                                                          8, 1, 0, loc));
                                    }
                                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_p, addr0, -1, 0,
                                                                      8, 1, 0, loc));
                                    continue;
                                }
                                if (j == piv_copy) {
                                    /* After latch COPY of piv, also step pointer. */
                                    opt_push_inst(&out, fn->insts.data[j]);
                                    opt_push_inst(&out, opt_make_inst(IR_CONST, c_inc, -1, -1,
                                                                      scale, 8, 1, 0, loc));
                                    opt_push_inst(&out, opt_make_inst(IR_ADD, pnext, phi_p, c_inc,
                                                                      0, 8, 1, 0, loc));
                                    opt_push_inst(&out, opt_make_inst(IR_COPY, phi_p, pnext, -1, 0,
                                                                      8, 1, 0, loc));
                                    continue;
                                }
                                if (j == ai) {
                                    /* Address ADD → COPY from pointer IV. */
                                    opt_push_inst(&out, opt_make_inst(IR_COPY, ad->dst, phi_p,
                                                                      -1, 0, 8, 1, 0, loc));
                                    continue;
                                }
                                opt_push_inst(&out, fn->insts.data[j]);
                            }
                            free(fn->insts.data);
                            fn->insts = out;
                            changed = 1;
                            break;
                        }
                    }
                    if (changed) break;
                    (void)off;
                }
            }
            free(in_loop);
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}




/* Fold `acc1 = acc0 + x; acc2 = acc1 + y` into `t = x + y; acc2 = acc0 + t`
 * when x,y are independent of the acc chain (gcc -O1 sroa: xor and sum
 * combined before the single add into acc). */
static int opt_combine_acc_adds(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 4) return 0;

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c >= 0 && in->c < nv)
            use_cnt[in->c]++;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                use_cnt[in->call_callee]++;
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] >= 0 && in->call_args[k] < nv)
                    use_cnt[in->call_args[k]]++;
        }
    }

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    int cur = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_LABEL && i > 0) cur++;
        inst_blk[i] = cur;
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_BR || op == IR_CBR || op == IR_RETURN || op == IR_BR_TABLE)
            cur++;
    }

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *a2 = &fn->insts.data[i];
        if (a2->op != IR_ADD || a2->is_float || a2->width != 4) continue;
        if (a2->a < 0 || a2->a >= nv || a2->b < 0 || a2->b >= nv) continue;
        /* a2 = acc1 + y  (or y + acc1) */
        for (int side = 0; side < 2; side++) {
            IRValue acc1 = side ? a2->b : a2->a;
            IRValue y = side ? a2->a : a2->b;
            if (use_cnt[acc1] != 1 || udef[acc1] < 0) continue;
            size_t ai = (size_t)udef[acc1];
            if (ai >= i || inst_blk[ai] != inst_blk[i]) continue;
            IRInst *a1 = &fn->insts.data[ai];
            if (a1->op != IR_ADD || a1->is_float || a1->width != a2->width) continue;
            if (a1->a < 0 || a1->b < 0) continue;
            /* a1 = acc0 + x */
            IRValue acc0 = -1, x = -1;
            if (a1->a != y && a1->b != y) {
                /* either side can be acc0; prefer the multi-def phi-like */
                if (def_cnt[a1->a] >= 2) { acc0 = a1->a; x = a1->b; }
                else if (def_cnt[a1->b] >= 2) { acc0 = a1->b; x = a1->a; }
                else { acc0 = a1->a; x = a1->b; }
            } else continue;
            if (x < 0 || x >= nv || y < 0 || y >= nv || acc0 < 0) continue;
            if (x == acc0 || y == acc0 || x == acc1 || y == acc1) continue;
            /* Keep `(acc + i) + C` for codegen `lea C(%acc,%i)`.  Pulling a
             * constant into `t = i + C; acc + t` undoes reassoc and blocks lea. */
            if (is_const[x] || is_const[y]) continue;
            /* x and y must not be redefined between a1 and a2, and not be acc1 */
            int bad = 0;
            for (size_t k = ai + 1; k < i; k++) {
                IRValue d = fn->insts.data[k].dst;
                if (d == x || d == y || d == acc0) { bad = 1; break; }
            }
            if (bad) continue;
            /* Rewrite: keep a1 as t = x + y; a2 = acc0 + t.
             * Only when a1's sole use is a2 (use_cnt==1). */
            if (use_cnt[acc1] != 1) continue;
            a1->a = x;
            a1->b = y;
            a2->a = acc0;
            a2->b = acc1; /* t */
            changed = 1;
            break;
        }
    }
    free(inst_blk); free(use_cnt); free(def_cnt); free(udef);
    free(is_const); free(cval);
    return changed;
}

/* Rewrite ((a^b)+a)+b or ((a^b)+b)+a into (a^b)+(a+b) so isel can
 * emit lea(a,b) + one add (gcc -O1 sroa). */
static int opt_form_xor_ab_sum(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 3) return 0;

    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c >= 0 && in->c < nv)
            use_cnt[in->c]++;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
                use_cnt[in->call_callee]++;
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] >= 0 && in->call_args[k] < nv)
                    use_cnt[in->call_args[k]]++;
        }
    }

    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    int cur = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_LABEL && i > 0) cur++;
        inst_blk[i] = cur;
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_BR || op == IR_CBR || op == IR_RETURN || op == IR_BR_TABLE)
            cur++;
    }

    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *outer = &fn->insts.data[i];
        if (outer->op != IR_ADD || outer->is_float || outer->width != 4) continue;
        if (outer->a < 0 || outer->a >= nv || outer->b < 0 || outer->b >= nv)
            continue;
        for (int side = 0; side < 2; side++) {
            IRValue mid = side ? outer->b : outer->a;
            IRValue z = side ? outer->a : outer->b;
            if (use_cnt[mid] != 1 || udef[mid] < 0) continue;
            size_t mi = (size_t)udef[mid];
            if (mi >= i || inst_blk[mi] != inst_blk[i]) continue;
            IRInst *mid_add = &fn->insts.data[mi];
            if (mid_add->op != IR_ADD || mid_add->is_float
                || mid_add->width != outer->width)
                continue;
            if (mid_add->a < 0 || mid_add->b < 0) continue;
            /* mid = xor_v + w */
            for (int ms = 0; ms < 2; ms++) {
                IRValue xor_v = ms ? mid_add->b : mid_add->a;
                IRValue w = ms ? mid_add->a : mid_add->b;
                if (udef[xor_v] < 0) continue;
                size_t xi = (size_t)udef[xor_v];
                if (xi >= mi || inst_blk[xi] != inst_blk[i]) continue;
                const IRInst *xr = &fn->insts.data[xi];
                if (xr->op != IR_BXOR || xr->is_float || xr->width != outer->width)
                    continue;
                if (xr->a < 0 || xr->b < 0) continue;
                /* {w,z} must be {xr->a, xr->b} */
                int ok = (w == xr->a && z == xr->b)
                      || (w == xr->b && z == xr->a);
                if (!ok) continue;
                if (w == z) continue; /* would be x+x; leave alone */
                /* Avoid redefs of a/b between xor and outer. */
                int bad = 0;
                for (size_t k = xi + 1; k < i; k++) {
                    IRValue d = fn->insts.data[k].dst;
                    if (d == xr->a || d == xr->b) { bad = 1; break; }
                }
                if (bad) continue;
                /* Rewrite mid_add to ADD(a,b); outer to ADD(xor, mid). */
                mid_add->a = xr->a;
                mid_add->b = xr->b;
                outer->a = xor_v;
                outer->b = mid;
                changed = 1;
                goto next_inst;
            }
        }
        next_inst:;
    }
    free(inst_blk); free(use_cnt); free(def_cnt); free(udef);
    return changed;
}

/* LFTR a step-1 index test onto a sibling pointer IV: `i < N` / `i != N`
 * becomes `ptr != end` with end = base + N*scale in the preheader (gcc). */
static int opt_lftr_to_pointer(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg; cfg_build(&cfg, &fn->insts);
    DomTree dt; domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;
            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            /* Find pointer IV (width 8, const step 1/4/8) and either a
             * step-1 upward index or a countdown (SUB 1) trip IV. */
            IRValue ptr = -1, idx = -1;
            int64_t pstep = 0, idx_init = -1, bound = -1;
            size_t ptr_copy = (size_t)-1, idx_copy = (size_t)-1;
            int cmp_is[8], ncmp = 0;
            int countdown = 0;

            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *cp = &fn->insts.data[i];
                /* In-place SUB countdown: dst = dst - 1 (def_cnt 2). */
                if (cp->op == IR_SUB && !cp->is_float && cp->dst >= 0
                    && cp->dst < nv && def_cnt[cp->dst] == 2
                    && !opt_val_float(fn, cp->dst)
                    && opt_val_width(fn, cp->dst) == 4
                    && cp->a == cp->dst && cp->b >= 0 && cp->b < nv
                    && is_const[cp->b] && cval[cp->b] == 1) {
                    idx = cp->dst; idx_copy = i; countdown = 1;
                    for (size_t j = cfg.blocks[pre].start;
                         j < cfg.blocks[pre].end; j++) {
                        IRInst *in = &fn->insts.data[j];
                        if (in->op == IR_COPY && in->dst == idx && in->a >= 0
                            && in->a < nv && is_const[in->a])
                            idx_init = cval[in->a];
                        else if (in->op == IR_CONST && in->dst == idx)
                            idx_init = in->imm;
                    }
                    continue;
                }
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_float(fn, cp->dst)) continue;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->is_float) continue;
                int64_t st = 0;
                if (ad->op == IR_ADD) {
                    if (ad->a == cp->dst && ad->b >= 0 && ad->b < nv
                        && is_const[ad->b])
                        st = cval[ad->b];
                    else if (ad->b == cp->dst && ad->a >= 0 && ad->a < nv
                             && is_const[ad->a])
                        st = cval[ad->a];
                    else continue;
                } else if (ad->op == IR_SUB && ad->a == cp->dst && ad->b >= 0
                           && ad->b < nv && is_const[ad->b]
                           && cval[ad->b] == 1
                           && opt_val_width(fn, cp->dst) == 4) {
                    /* COPY form of countdown: t = iv - 1; iv = t. */
                    idx = cp->dst; idx_copy = i; countdown = 1;
                    for (size_t j = cfg.blocks[pre].start;
                         j < cfg.blocks[pre].end; j++) {
                        IRInst *in = &fn->insts.data[j];
                        if (in->op == IR_COPY && in->dst == idx && in->a >= 0
                            && in->a < nv && is_const[in->a])
                            idx_init = cval[in->a];
                        else if (in->op == IR_CONST && in->dst == idx)
                            idx_init = in->imm;
                    }
                    continue;
                } else continue;
                int w = opt_val_width(fn, cp->dst);
                if (w == 8 && (st == 1 || st == 4 || st == 8)) {
                    ptr = cp->dst; pstep = st; ptr_copy = i;
                } else if (w == 4 && st == 1 && !countdown) {
                    idx = cp->dst; idx_copy = i;
                    for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                        IRInst *in = &fn->insts.data[j];
                        if (in->op == IR_COPY && in->dst == idx && in->a >= 0
                            && in->a < nv && is_const[in->a])
                            idx_init = cval[in->a];
                        else if (in->op == IR_CONST && in->dst == idx)
                            idx_init = in->imm;
                    }
                }
            }
            if (ptr < 0 || idx < 0 || idx_init < 0 || pstep < 1) continue;
            (void)ptr_copy; (void)idx_copy;
            /* Trip test must be the compare feeding the latch's or the
             * header's terminating CBR.  An inner compare on the same
             * index (e.g. `(i < 32) ? tab[i] : 0` in the body of an
             * i < 256 loop, possibly in the same block as the latch)
             * is not the controlling test: rewriting it to NE(ptr, end)
             * evaluates it past the bound where ptr has moved on. */
            int ctrl = 0;
            for (int pass = 0; pass < 2 && !ctrl; pass++) {
                int bi = (pass == 0) ? (int)latch : header;
                if (pass == 1 && header == (int)latch) continue;
                const CFGBlock *bb = &cfg.blocks[bi];
                size_t ti = bb->end;
                while (ti > bb->start
                       && fn->insts.data[ti - 1].op == IR_DBG_VALUE)
                    ti--;
                if (ti == bb->start) continue;
                const IRInst *term = &fn->insts.data[ti - 1];
                if (term->op != IR_CBR || term->a < 0 || term->a >= nv
                    || udef[term->a] < 0)
                    continue;
                /* The controlling CBR must actually exit the loop: an
                 * inner diamond CBR in the header block (both arms in
                 * the loop) is not the trip test. */
                {
                    int has_exit_succ = 0;
                    for (size_t si2 = 0; si2 < bb->num_succs; si2++) {
                        int succ = bb->succs[si2];
                        if (succ != header
                            && !domtree_dominates(&dt, header, succ))
                            has_exit_succ = 1;
                    }
                    if (!has_exit_succ) continue;
                }
                IRInst *in = &fn->insts.data[udef[term->a]];
                if ((in->op != IR_LT && in->op != IR_NE) || in->is_float)
                    continue;
                IRValue lhs = in->a;
                int peel = 0;
                while (lhs >= 0 && lhs < nv && lhs != idx && peel++ < 4
                       && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                    const IRInst *d = &fn->insts.data[udef[lhs]];
                    if (d->op != IR_COPY) break;
                    lhs = d->a;
                }
                if (lhs != idx) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                int64_t b = cval[in->b];
                if (countdown) {
                    if (b != 0 || in->op != IR_NE) continue;
                    if (idx_init < 1) continue;
                    bound = idx_init;
                } else {
                    if (b <= idx_init) continue;
                    bound = b;
                }
                ctrl = 1;
            }
            if (!ctrl || bound < 0) continue;

            /* Collect the dupplicated trip compares: only compares that
             * feed a terminating CBR of the latch, header or preheader
             * block (while-form entry copy).  Body compares (selects,
             * guards) on the same index are never loop-exit tests. */
            {
                int cblks[3] = { (int)latch, header, pre };
                for (int cbi = 0; cbi < 3 && ncmp < 8; cbi++) {
                    const CFGBlock *bb = &cfg.blocks[cblks[cbi]];
                    size_t ti = bb->end;
                    while (ti > bb->start
                           && fn->insts.data[ti - 1].op == IR_DBG_VALUE)
                        ti--;
                    if (ti == bb->start) continue;
                    const IRInst *term = &fn->insts.data[ti - 1];
                    if (term->op != IR_CBR || term->a < 0 || term->a >= nv
                        || udef[term->a] < 0)
                        continue;
                    {
                        int has_exit_succ = 0;
                        for (size_t si2 = 0; si2 < bb->num_succs; si2++) {
                            int succ = bb->succs[si2];
                            if (succ != header
                                && !domtree_dominates(&dt, header, succ))
                                has_exit_succ = 1;
                        }
                        if (!has_exit_succ) continue;
                    }
                    size_t i = (size_t)udef[term->a];
                    IRInst *in = &fn->insts.data[i];
                    if ((in->op != IR_LT && in->op != IR_NE) || in->is_float)
                        continue;
                    IRValue lhs = in->a;
                    int peel = 0;
                    while (lhs >= 0 && lhs < nv && lhs != idx && peel++ < 4
                           && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                        const IRInst *d = &fn->insts.data[udef[lhs]];
                        if (d->op != IR_COPY) break;
                        lhs = d->a;
                    }
                    if (lhs != idx) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b])
                        continue;
                    int64_t b = cval[in->b];
                    if (countdown) {
                        if (b != 0 || in->op != IR_NE) continue;
                    } else {
                        if (b != bound) continue;
                    }
                    int dup = 0;
                    for (int c2 = 0; c2 < ncmp; c2++)
                        if (cmp_is[c2] == (int)i) dup = 1;
                    if (!dup) cmp_is[ncmp++] = (int)i;
                }
            }
            if (ncmp < 1) continue;
            /* Countdown: nbytes = init * step; upward: (bound-init)*step. */
            if (countdown)
                idx_init = 0; /* so nbytes = (bound - 0) * pstep below */

            /* Pointer init in pre: COPY ptr = base_addr. */
            IRValue base = -1;
            size_t ptr_init_at = (size_t)-1;
            for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                IRInst *in = &fn->insts.data[j];
                if (in->op == IR_COPY && in->dst == ptr && in->a >= 0) {
                    base = in->a;
                    ptr_init_at = j;
                }
            }
            if (base < 0 || ptr_init_at == (size_t)-1) continue;

            /* end = base + (bound - idx_init) * pstep */
            int64_t nbytes = (bound - idx_init) * pstep;
            if (nbytes <= 0 || nbytes > 0x7fffffffLL) continue;

            SourceLoc loc = fn->insts.data[cmp_is[0]].loc;
            IRValue kc = fn->next_value_id++;
            IRValue endv = fn->next_value_id++;
            opt_set_value_meta(fn, kc, 8, 1, 0);
            opt_set_value_meta(fn, endv, 8, 1, 0);

            IRInstArray out;
            out.cap = fn->insts.len + 8;
            out.len = 0;
            out.data = xmalloc(out.cap * sizeof(IRInst));

            for (size_t j = 0; j < fn->insts.len; j++) {
                if (j == ptr_init_at) {
                    opt_push_inst(&out, fn->insts.data[j]);
                    opt_push_inst(&out, opt_make_inst(IR_CONST, kc, -1, -1, nbytes,
                                                      8, 1, 0, loc));
                    /* end = ptr + nbytes (not base): lets GADDR die at the
                     * COPY so the IV can sit in the lea register (gcc ivsr). */
                    opt_push_inst(&out, opt_make_inst(IR_ADD, endv, ptr, kc, 0,
                                                      8, 1, 0, loc));
                    continue;
                }
                int is_cmp = 0;
                for (int c = 0; c < ncmp; c++)
                    if (cmp_is[c] == (int)j) { is_cmp = 1; break; }
                if (is_cmp) {
                    IRInst *old = &fn->insts.data[j];
                    /* ptr != end (unsigned/NE). Keep CBR linkage via dst. */
                    IRInst ne = opt_make_inst(IR_NE, old->dst, ptr, endv, 0,
                                              8, 1, 0, old->loc);
                    opt_push_inst(&out, ne);
                    continue;
                }
                opt_push_inst(&out, fn->insts.data[j]);
            }
            free(fn->insts.data);
            fn->insts = out;
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* After copyprop, `end = ADD gaddr, nbytes` may be restored from
 * `end = ADD ptr, nbytes` where ptr = COPY gaddr.  Retarget end onto ptr
 * so gaddr dies at the COPY and the IV can occupy the lea register
 * (gcc ivsr second loop: add to the lea reg, end in another). */
static int opt_end_add_use_ptr_iv(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 6) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *ad = &fn->insts.data[i];
        if (ad->op != IR_ADD || ad->is_float || ad->dst < 0 || ad->dst >= nv)
            continue;
        if (def_cnt[ad->dst] != 1) continue;
        IRValue base = -1;
        if (ad->a >= 0 && ad->a < nv && ad->b >= 0 && ad->b < nv) {
            if (is_const[ad->b] && !is_const[ad->a]) {
                base = ad->a;
            } else if (is_const[ad->a] && !is_const[ad->b]) {
                base = ad->b;
            }
        }
        if (base < 0 || udef[base] < 0) continue;
        IROpcode bop = fn->insts.data[udef[base]].op;
        if (bop != IR_GADDR && bop != IR_FADDR && bop != IR_ADDR) continue;
        /* Find dominating `ptr = COPY base` before this ADD. Prefer the
         * nearest one whose dst is a multi-def pointer IV (width 8). */
        IRValue ptr = -1;
        size_t ptr_at = (size_t)-1;
        for (size_t j = 0; j < i; j++) {
            IRInst *cp = &fn->insts.data[j];
            if (cp->op != IR_COPY || cp->a != base) continue;
            if (cp->dst < 0 || cp->dst >= nv) continue;
            if (opt_val_width(fn, cp->dst) != 8) continue;
            if (def_cnt[cp->dst] < 2) continue;
            ptr = cp->dst;
            ptr_at = j;
        }
        if (ptr < 0 || ptr_at == (size_t)-1) continue;
        /* end must be used with ptr in an EQ/NE/LT/LE compare. */
        int used_with_ptr = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            IRInst *u = &fn->insts.data[j];
            if (u->op != IR_EQ && u->op != IR_NE && u->op != IR_LT
                && u->op != IR_LE && u->op != IR_GT && u->op != IR_GE)
                continue;
            if ((u->a == ad->dst && u->b == ptr)
                || (u->b == ad->dst && u->a == ptr)) {
                used_with_ptr = 1; break;
            }
        }
        if (!used_with_ptr) continue;
        /* Only rewrite when base has no use between ptr COPY and ADD
         * other than this ADD — keeps first-loop GADDR live for its own IV. */
        int other = 0;
        for (size_t j = ptr_at + 1; j < fn->insts.len && !other; j++) {
            if (j == i) continue;
            IRInst *u = &fn->insts.data[j];
            if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE)
                continue;
            if (u->a == base) other = 1;
            if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                && u->b == base)
                other = 1;
            if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == base)
                other = 1;
        }
        if (other) continue;
        if (ad->a == base) ad->a = ptr;
        else ad->b = ptr;
        changed = 1;
        break;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* When a step-1 primary IV is only used for the trip test and to feed a
 * multi-use secondary (init C, step A), LFTR the test onto the secondary
 * (`sec != A*N+C`) and drop the primary — gcc ivsr shape. */

/* Peel a positive secondary-IV init C into `acc += iv` uses as
 * `(acc + iv) + C` so isel emits `lea C(%acc,%iv)`, and keep the trip
 * compare on 0..bound-C (gcc -O1 gvn).  Runs after lftr_to_secondary. */
static int opt_iv_peel_init_to_lea(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg; cfg_build(&cfg, &fn->insts);
    DomTree dt; domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;
            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end && !changed; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_width(fn, cp->dst) != 4) continue;
                if (opt_val_float(fn, cp->dst)) continue;
                IRValue iv = cp->dst, nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t step = 0;
                if (ad->a == iv && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    step = cval[ad->b];
                else if (ad->b == iv && ad->a >= 0 && ad->a < nv && is_const[ad->a])
                    step = cval[ad->a];
                else continue;
                if (step < 2 || step > 65536) continue;

                int64_t init = -1; size_t init_i = (size_t)-1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == iv && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init = cval[in->a]; init_i = j;
                    } else if (in->op == IR_CONST && in->dst == iv) {
                        init = in->imm; init_i = j;
                    }
                }
                if (init <= 0 || init_i == (size_t)-1) continue;

                int cmp_i = -1; int64_t bound = -1; IRValue bound_v = -1;
                for (size_t j = 0; j < fn->insts.len; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op != IR_NE && in->op != IR_LT) continue;
                    if (in->a != iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    bound = cval[in->b]; bound_v = in->b; cmp_i = (int)j;
                    break;
                }
                if (cmp_i < 0 || bound <= init) continue;

                size_t adds[8]; int nadd = 0; int ok = 1;
                for (size_t j = 0; j < fn->insts.len && ok; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (!o1_inst_uses_val(in, iv)) continue;
                    if ((size_t)udef[nxt] == j) continue;
                    if (in->op == IR_COPY && in->dst == iv) continue;
                    if (j == (size_t)cmp_i) continue;
                    if (in->op != IR_ADD || in->is_float) { ok = 0; break; }
                    IRValue other = -1;
                    if (in->a == iv) other = in->b;
                    else if (in->b == iv) other = in->a;
                    else { ok = 0; break; }
                    if (other < 0 || other >= nv || is_const[other]) {
                        ok = 0; break;
                    }
                    if (nadd < 8) adds[nadd++] = j;
                    else ok = 0;
                }
                if (!ok || nadd < 1) continue;

                int64_t new_bound = bound - init;
                if (new_bound <= 0 || new_bound > 0x7fffffffLL) continue;

                /* Zero init. */
                IRInst *init_ins = &fn->insts.data[init_i];
                if (init_ins->op == IR_CONST && init_ins->dst == iv)
                    init_ins->imm = 0;
                else if (init_ins->op == IR_COPY && init_ins->a >= 0
                         && init_ins->a < nv && def_cnt[init_ins->a] == 1
                         && udef[init_ins->a] >= 0
                         && fn->insts.data[udef[init_ins->a]].op == IR_CONST) {
                    fn->insts.data[udef[init_ins->a]].imm = 0;
                    cval[init_ins->a] = 0;
                } else continue;

                /* Lower bound. */
                if (def_cnt[bound_v] == 1 && udef[bound_v] >= 0
                    && fn->insts.data[udef[bound_v]].op == IR_CONST) {
                    fn->insts.data[udef[bound_v]].imm = new_bound;
                    cval[bound_v] = new_bound;
                } else continue;

                /* Process adds from back to front so indices stay valid. */
                for (int a = nadd - 1; a >= 0; a--) {
                    size_t ai = adds[a];
                    IRInst *add = &fn->insts.data[ai];
                    IRValue old_dst = add->dst;
                    int w = add->width, uns = add->is_unsigned;
                    SourceLoc loc = add->loc;
                    IRValue mid = fn->next_value_id++;
                    opt_set_value_meta(fn, mid, w, uns, 0);
                    add->dst = mid;
                    IRValue kc = o1_insert_const(fn, init, w, uns, loc, ai + 1);
                    /* Room for outer ADD at ai+2. */
                    if (fn->insts.len + 1 > fn->insts.cap) {
                        size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
                        while (ncap < fn->insts.len + 1) ncap *= 2;
                        fn->insts.cap = ncap;
                        fn->insts.data = xrealloc(fn->insts.data,
                                                  ncap * sizeof(IRInst));
                    }
                    memmove(&fn->insts.data[ai + 3], &fn->insts.data[ai + 2],
                            (fn->insts.len - (ai + 2)) * sizeof(IRInst));
                    fn->insts.data[ai + 2] = opt_make_inst(IR_ADD, old_dst, mid, kc,
                                                           0, w, uns, 0, loc);
                    fn->insts.len++;
                }
                changed = 1;
            }
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

static int opt_lftr_to_secondary(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg; cfg_build(&cfg, &fn->insts);
    DomTree dt; domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;
            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            /* Collect IVs in latch. */
            typedef struct { IRValue iv; int64_t step, init; size_t step_i, copy_i, init_i; } IV;
            IV ivs[8]; int niv = 0;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end && niv < 8; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_width(fn, cp->dst) != 4) continue;
                if (opt_val_float(fn, cp->dst)) continue;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t st = 0;
                if (ad->a == cp->dst && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    st = cval[ad->b];
                else if (ad->b == cp->dst && ad->a >= 0 && ad->a < nv && is_const[ad->a])
                    st = cval[ad->a];
                else continue;
                if (st < 1 || st > 65536) continue;
                int64_t init = -1; size_t init_i = (size_t)-1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == cp->dst && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init = cval[in->a]; init_i = j;
                    } else if (in->op == IR_CONST && in->dst == cp->dst) {
                        init = in->imm; init_i = j;
                    }
                }
                if (init < 0 || init_i == (size_t)-1) continue;
                ivs[niv].iv = cp->dst; ivs[niv].step = st; ivs[niv].init = init;
                ivs[niv].step_i = (size_t)udef[nxt]; ivs[niv].copy_i = i;
                ivs[niv].init_i = init_i; niv++;
            }
            if (niv < 2) continue;

            int pri = -1, sec = -1;
            for (int a = 0; a < niv; a++) {
                if (ivs[a].step != 1) continue;
                for (int b = 0; b < niv; b++) {
                    if (a == b) continue;
                    if (ivs[b].step < 2) continue;
                    /* sec.init should equal A*pri.init + bias; bias absorbed →
                     * often pri.init=0, sec.init=C. */
                    int64_t expect = 0;
                    if (o1_mul_overflow_bound(ivs[b].step, ivs[a].init, &expect,
                                              0, 4)) continue;
                    /* Allow sec.init == expect or expect+small already absorbed. */
                    if (ivs[b].init != expect && !(ivs[a].init == 0 && ivs[b].init >= 1
                        && ivs[b].init < ivs[b].step)) continue;
                    pri = a; sec = b; break;
                }
                if (pri >= 0) break;
            }
            if (pri < 0 || sec < 0) continue;

            IRValue piv = ivs[pri].iv, siv = ivs[sec].iv;
            int64_t A = ivs[sec].step, C = ivs[sec].init;

            /* Find NE/LT of piv vs const bound. */
            int cmp_i = -1; int64_t bound = -1;
            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *in = &fn->insts.data[i];
                if ((in->op != IR_NE && in->op != IR_LT) || in->is_float) continue;
                IRValue lhs = in->a;
                int peel = 0;
                while (lhs >= 0 && lhs < nv && lhs != piv && peel++ < 4
                       && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                    IRInst *d = &fn->insts.data[udef[lhs]];
                    if (d->op != IR_COPY) break;
                    lhs = d->a;
                }
                if (lhs != piv) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                bound = cval[in->b];
                if (bound <= ivs[pri].init) continue;
                if ((bound - ivs[pri].init) % 1 != 0) continue;
                cmp_i = (int)i; break;
            }
            if (cmp_i < 0 || bound < 0) continue;

            /* Primary uses: only step/copy/init, the cmp, and feeding sec step. */
            int ok = 1;
            for (size_t i = 0; i < fn->insts.len && ok; i++) {
                IRInst *in = &fn->insts.data[i];
                if (!o1_inst_uses_val(in, piv)) continue;
                if ((size_t)i == ivs[pri].step_i || (size_t)i == ivs[pri].copy_i
                    || (size_t)i == ivs[pri].init_i) continue;
                if (i == (size_t)cmp_i) continue;
                if (in->op == IR_COPY && in->dst == piv) continue;
                /* Allow use in forming sec: MUL or the step add of sec that
                 * does not literally use piv (sec is independent after SR). */
                ok = 0;
            }
            if (!ok) continue;

            int64_t new_bound = C + A * (bound - ivs[pri].init);
            if (new_bound <= C || new_bound > 0x7fffffffLL) continue;

            /* Rewrite cmp to use siv; change bound const. */
            IRInst *cmp = &fn->insts.data[cmp_i];
            IRValue old_b = cmp->b;
            if (def_cnt[old_b] == 1 && udef[old_b] >= 0
                && fn->insts.data[udef[old_b]].op == IR_CONST) {
                fn->insts.data[udef[old_b]].imm = new_bound;
                cval[old_b] = new_bound;
            } else {
                IRValue kc = fn->next_value_id++;
                opt_set_value_meta(fn, kc, 4, cmp->is_unsigned, 0);
                /* insert const before cmp by rebuilding — skip for simplicity */
                continue;
            }
            cmp->a = siv;
            cmp->op = IR_NE; /* exact trip */
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* Undo lea-friendly IV strength reduction when the primary IV still owns
 * the trip test.  After opt_iv_sr, `i*3` may become a step-3 secondary IV
 * while `i` remains for the compare and other uses.  gcc -O1 instead keeps
 * the step-1 IV and emits `lea (i,i,2)` for the multiply.  Only expand when
 * the factor is 3/5/9 (lea-friendly) and every non-IV use of the secondary
 * is a simple ALU operand — never address math — so the rewrite is a pure
 * strength demotion back to MUL that isel turns into lea. */
static int opt_iv_expand_lea_sr(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            int pre = -1, n_pre = 0, n_latch = 0;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb == (int)latch) n_latch++;
                else { pre = pb; n_pre++; }
            }
            if (n_pre != 1 || n_latch != 1 || pre < 0) continue;

            typedef struct {
                IRValue iv, nxt;
                int64_t step, init;
                size_t step_i, copy_i, init_i;
                int w, uns;
            } EIV;
            EIV ivs[8];
            int niv = 0;

            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end && niv < 8; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] < 2 || opt_val_float(fn, cp->dst)) continue;
                if (opt_val_width(fn, cp->dst) != 4) continue;
                IRValue iv = cp->dst;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t step = 0;
                if (ad->a == iv && ad->b >= 0 && ad->b < nv && is_const[ad->b]
                    && cval[ad->b] > 0 && cval[ad->b] <= 65536)
                    step = cval[ad->b];
                else if (ad->b == iv && ad->a >= 0 && ad->a < nv && is_const[ad->a]
                         && cval[ad->a] > 0 && cval[ad->a] <= 65536)
                    step = cval[ad->a];
                else
                    continue;
                int64_t init = -1;
                size_t init_i = (size_t)-1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == iv && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init = cval[in->a];
                        init_i = j;
                    } else if (in->op == IR_CONST && in->dst == iv) {
                        init = in->imm;
                        init_i = j;
                    }
                }
                if (init < 0 || init_i == (size_t)-1) continue;
                ivs[niv].iv = iv;
                ivs[niv].nxt = nxt;
                ivs[niv].step = step;
                ivs[niv].init = init;
                ivs[niv].step_i = (size_t)udef[nxt];
                ivs[niv].copy_i = i;
                ivs[niv].init_i = init_i;
                ivs[niv].w = 4;
                ivs[niv].uns = opt_val_unsigned(fn, iv);
                niv++;
            }
            if (niv < 2) continue;

            int pri = -1, sec = -1;
            for (int a = 0; a < niv; a++) {
                if (ivs[a].step != 1) continue;
                /* Primary must own an exact-trip LT/NE. */
                int owns = 0;
                for (size_t ci = 0; ci < fn->insts.len; ci++) {
                    IRInst *in = &fn->insts.data[ci];
                    if ((in->op != IR_LT && in->op != IR_NE) || in->is_float)
                        continue;
                    IRValue lhs = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                    if (lhs != ivs[a].iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    int linked = 0;
                    for (size_t j = ci + 1; j < fn->insts.len && j < ci + 6; j++) {
                        IRInst *cbr = &fn->insts.data[j];
                        if (cbr->op != IR_CBR || cbr->a != in->dst) continue;
                        linked = 1;
                        break;
                    }
                    if (!linked) continue;
                    owns = 1;
                    break;
                }
                if (!owns) continue;
                for (int b = 0; b < niv; b++) {
                    if (a == b) continue;
                    int64_t A = ivs[b].step;
                    if (A != 3 && A != 5 && A != 9) continue;
                    if (ivs[b].uns != ivs[a].uns) continue;
                    int64_t expect = 0;
                    if (o1_mul_overflow_bound(A, ivs[a].init, &expect,
                                              ivs[a].uns, 4))
                        continue;
                    if (ivs[b].init != expect) continue;
                    pri = a;
                    sec = b;
                    break;
                }
                if (pri >= 0) break;
            }
            if (pri < 0 || sec < 0) continue;

            IRValue piv = ivs[pri].iv;
            IRValue siv = ivs[sec].iv;
            int64_t A = ivs[sec].step;
            int uns = ivs[pri].uns;

            /* Every non-IV use of siv must be a simple ALU/COPY operand.
             * Peel path COPYs (v11=COPY v5) so lea-friendly i*3/i*5 IVs
             * demote even when the use is behind a COPY — gcc remats with
             * lea (%rax,%rax,2/4) on the path instead of keeping +3/+5 IVs. */
            int ok = 1;
            size_t use_is[16];
            int nuse = 0;
            for (size_t i = 0; i < fn->insts.len && ok; i++) {
                IRInst *in = &fn->insts.data[i];
                if (!o1_inst_uses_val(in, siv)) continue;
                if (i == ivs[sec].step_i) continue;
                /* Header/latch phi: COPY dst=siv (may also read siv). */
                if (in->op == IR_COPY && in->dst == siv) continue;
                if (in->op == IR_ADD || in->op == IR_SUB || in->op == IR_BXOR
                    || in->op == IR_BAND || in->op == IR_BOR || in->op == IR_MUL
                    || in->op == IR_EQ || in->op == IR_NE || in->op == IR_LT
                    || in->op == IR_LE || in->op == IR_GT || in->op == IR_GE
                    || (in->op == IR_COPY && in->a == siv && in->dst != siv)) {
                    if (nuse < 16) use_is[nuse++] = i;
                    else ok = 0;
                    continue;
                }
                ok = 0;
            }
            /* Pure i*A (init linked, A in {3,5,9}): demote all ALU/COPY
             * uses to MUL(pri,A) so isel emits path lea; multi-use OK. */
            if (!ok || nuse < 1) continue;

            /* Rebuild: drop secondary IV chain; rewrite uses to MUL(pri,A). */
            IRInstArray out;
            out.len = 0;
            out.cap = fn->insts.len + (size_t)nuse * 2 + 8;
            out.data = xmalloc(out.cap * sizeof(IRInst));

            char *skip = xmalloc(fn->insts.len);
            memset(skip, 0, fn->insts.len);
            skip[ivs[sec].step_i] = 1;
            skip[ivs[sec].copy_i] = 1;
            skip[ivs[sec].init_i] = 1;
            /* Header COPY of siv (phi from latch). */
            for (size_t i = cfg.blocks[header].start; i < cfg.blocks[header].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_COPY && in->dst == siv) skip[i] = 1;
            }
            /* Step's CONST A if sole-used by the step ADD. */
            {
                IRInst *ad = &fn->insts.data[ivs[sec].step_i];
                IRValue cv = (ad->a == siv) ? ad->b : ad->a;
                if (cv >= 0 && cv < nv && def_cnt[cv] == 1 && udef[cv] >= 0
                    && is_const[cv] && cval[cv] == A) {
                    int only = 1;
                    for (size_t i = 0; i < fn->insts.len; i++) {
                        if ((size_t)i == ivs[sec].step_i) continue;
                        if (o1_inst_uses_val(&fn->insts.data[i], cv)) {
                            only = 0; break;
                        }
                    }
                    if (only) skip[udef[cv]] = 1;
                }
            }

            for (size_t i = 0; i < fn->insts.len; i++) {
                if (skip[i]) continue;
                int is_use = 0;
                for (int u = 0; u < nuse; u++)
                    if (use_is[u] == i) { is_use = 1; break; }
                if (is_use) {
                    IRInst *in = &fn->insts.data[i];
                    IRValue kc = fn->next_value_id++;
                    opt_set_value_meta(fn, kc, 4, uns, 0);
                    IRValue mv = fn->next_value_id++;
                    opt_set_value_meta(fn, mv, 4, uns, 0);
                    if (out.len + 3 > out.cap) {
                        out.cap *= 2;
                        out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                    }
                    out.data[out.len++] = opt_make_inst(IR_CONST, kc, -1, -1, A,
                                                         4, uns, 0, in->loc);
                    out.data[out.len++] = opt_make_inst(IR_MUL, mv, piv, kc, 0,
                                                         4, uns, 0, in->loc);
                    IRInst rep = *in;
                    o1_replace_use_val(&rep, siv, mv);
                    out.data[out.len++] = rep;
                } else {
                    if (out.len + 1 > out.cap) {
                        out.cap *= 2;
                        out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                    }
                    out.data[out.len++] = fn->insts.data[i];
                }
            }
            free(skip);
            free(fn->insts.data);
            fn->insts = out;
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}

/* IV bias (gcc ivopts subset): if a counted IV is only used for
 * `t = iv + C`, the step, and `iv < Bound` (possibly duplicated at
 * preheader/header), rewrite the IV to start at init+C and compare
 * against Bound+C so `t` becomes a COPY of the IV. */

/* Bias a step-1 IV through `acc = acc * C + iv + K` (omit-fp / LCG).
 * Drops the separate +K, starts iv at K, and lifts Bound to Bound+K so
 * the latch is `imul C; add iv; add $1; cmp Bound+K` (gcc -O1). */
static int opt_iv_bias_mul_add_const(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;
            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            /* Primary IV: init 0, step +1. */
            IRValue iv = -1;
            size_t step_i = (size_t)-1, init_i = (size_t)-1;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] != 2 || opt_val_width(fn, cp->dst) != 4) continue;
                if (opt_val_float(fn, cp->dst)) continue;
                IRValue nxt = cp->a;
                if (nxt < 0 || nxt >= nv || udef[nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t st = 0;
                if (ad->a == cp->dst && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    st = cval[ad->b];
                else if (ad->b == cp->dst && ad->a >= 0 && ad->a < nv && is_const[ad->a])
                    st = cval[ad->a];
                else continue;
                if (st != 1) continue;
                int64_t init = -1; size_t ii = (size_t)-1;
                for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                    IRInst *in = &fn->insts.data[j];
                    if (in->op == IR_COPY && in->dst == cp->dst && in->a >= 0
                        && in->a < nv && is_const[in->a]) {
                        init = cval[in->a]; ii = j;
                    } else if (in->op == IR_CONST && in->dst == cp->dst) {
                        init = in->imm; ii = j;
                    }
                }
                if (init != 0 || ii == (size_t)-1) continue;
                iv = cp->dst; step_i = (size_t)udef[nxt]; init_i = ii;
                break;
            }
            if (iv < 0) continue;

            /* Bound: LT/GE iv vs const Bound in loop. */
            size_t cmp_i = (size_t)-1;
            int64_t bound = 0;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (!domtree_dominates(&dt, header, (int)bi)) continue;
                for (size_t i = cfg.blocks[bi].start; i < cfg.blocks[bi].end; i++) {
                    IRInst *in = &fn->insts.data[i];
                    if ((in->op != IR_LT && in->op != IR_GE) || in->is_float) continue;
                    IRValue lhs = in->a;
                    int peel = 0;
                    while (lhs >= 0 && lhs < nv && lhs != iv && peel++ < 4) {
                        if (def_cnt[lhs] != 1 || udef[lhs] < 0) break;
                        IRInst *d = &fn->insts.data[udef[lhs]];
                        if (d->op != IR_COPY) break;
                        lhs = d->a;
                    }
                    if (lhs != iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    bound = cval[in->b];
                    cmp_i = i;
                    break;
                }
                if (cmp_i != (size_t)-1) break;
            }
            if (cmp_i == (size_t)-1 || bound <= 0) continue;

            /* Match body: m = MUL(acc, C); t1 = ADD(m, iv); t2 = ADD(t1, K);
             * acc = COPY t2.  Allow operand swaps. */
            IRValue acc = -1;
            size_t mul_i = (size_t)-1, t1_i = (size_t)-1, t2_i = (size_t)-1;
            size_t acc_copy_i = (size_t)-1;
            int64_t K = 0;
            /* Scan blocks dominated by header including latch. */
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (bi != (size_t)header && bi != latch
                    && !domtree_dominates(&dt, header, (int)bi))
                    continue;
                for (size_t i = cfg.blocks[bi].start; i < cfg.blocks[bi].end; i++) {
                    IRInst *cp = &fn->insts.data[i];
                    if (cp->op != IR_COPY || def_cnt[cp->dst] != 2) continue;
                    if (cp->dst == iv) continue;
                    IRValue t2 = cp->a;
                    if (t2 < 0 || t2 >= nv || udef[t2] < 0) continue;
                    IRInst *a2 = &fn->insts.data[udef[t2]];
                    if (a2->op != IR_ADD || a2->is_float) continue;
                    IRValue t1 = -1; int64_t kcand = 0; int have_k = 0;
                    if (a2->b >= 0 && a2->b < nv && is_const[a2->b]) {
                        t1 = a2->a; kcand = cval[a2->b]; have_k = 1;
                    } else if (a2->a >= 0 && a2->a < nv && is_const[a2->a]) {
                        t1 = a2->b; kcand = cval[a2->a]; have_k = 1;
                    }
                    if (!have_k || t1 < 0 || t1 >= nv || udef[t1] < 0) continue;
                    if (kcand == 0) continue;
                    IRInst *a1 = &fn->insts.data[udef[t1]];
                    if (a1->op != IR_ADD || a1->is_float) continue;
                    IRValue m = -1;
                    if (a1->a == iv) m = a1->b;
                    else if (a1->b == iv) m = a1->a;
                    else continue;
                    if (m < 0 || m >= nv || udef[m] < 0) continue;
                    IRInst *mu = &fn->insts.data[udef[m]];
                    if (mu->op != IR_MUL || mu->is_float) continue;
                    /* MUL(acc, C) or MUL(C, acc) */
                    IRValue other = -1;
                    if (mu->a == cp->dst) other = mu->b;
                    else if (mu->b == cp->dst) other = mu->a;
                    else continue;
                    if (other < 0 || other >= nv || !is_const[other]) continue;
                    if (cval[other] == 0 || cval[other] == 1) continue;
                    /* Unique payload pattern. */
                    if (acc >= 0) { acc = -2; break; }
                    acc = cp->dst;
                    mul_i = (size_t)udef[m];
                    t1_i = (size_t)udef[t1];
                    t2_i = (size_t)udef[t2];
                    acc_copy_i = i;
                    K = kcand;
                }
                if (acc == -2) break;
            }
            if (acc < 0) continue;

            /* iv payload uses must only be the matched t1 ADD (plus step/cmp). */
            int bad = 0;
            for (size_t i = 0; i < fn->insts.len && !bad; i++) {
                if (i == step_i || i == cmp_i || i == t1_i) continue;
                IRInst *u = &fn->insts.data[i];
                if (u->op == IR_COPY && u->dst == iv) continue; /* latch/pre */
                int hit = (u->a == iv);
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == iv)
                    hit = 1;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == iv)
                    hit = 1;
                if (hit) bad = 1;
            }
            if (bad) continue;
            if (bound > INT64_MAX - K) continue;
            int64_t new_bound = bound + K;

            /* Rewrite t2 = ADD(t1, K) → COPY t1 (K absorbed into iv). */
            {
                IRInst *a2 = &fn->insts.data[t2_i];
                a2->op = IR_COPY;
                a2->a = fn->insts.data[t1_i].dst;
                a2->b = -1;
                a2->imm = 0;
            }
            /* Bias iv init to K. */
            {
                IRInst *ini = &fn->insts.data[init_i];
                if (ini->op == IR_COPY) {
                    IRValue kc = o1_insert_const(fn, K, 4, 1, fn->loc, init_i);
                    /* insert may shift indices — refresh */
                    init_i++; /* const inserted before init_i */
                    if (step_i >= init_i) step_i++;
                    if (cmp_i >= init_i) cmp_i++;
                    if (mul_i >= init_i) mul_i++;
                    if (t1_i >= init_i) t1_i++;
                    if (t2_i >= init_i) t2_i++;
                    if (acc_copy_i >= init_i) acc_copy_i++;
                    fn->insts.data[init_i].a = kc;
                } else if (ini->op == IR_CONST) {
                    ini->imm = K;
                }
            }
            /* Lift bound. */
            {
                IRValue kb = o1_insert_const(fn, new_bound, 4, 1, fn->loc, cmp_i);
                cmp_i++;
                fn->insts.data[cmp_i].b = kb;
            }
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg); domtree_free(&dt);
    return changed;
}

static int opt_iv_bias(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 8 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            IRValue iv = -1;
            size_t step_i = (size_t)-1;
            for (size_t i = cfg.blocks[latch].start; i < cfg.blocks[latch].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op != IR_ADD || in->is_float) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b] || cval[in->b] != 1)
                    continue;
                if (in->a < 0 || in->dst < 0) continue;
                if (in->dst == in->a && def_cnt[in->a] >= 2) {
                    iv = in->a; step_i = i; break;
                }
                if (def_cnt[in->a] >= 2) {
                    int ok = 0;
                    for (size_t k = i + 1; k < cfg.blocks[latch].end; k++) {
                        IRInst *c = &fn->insts.data[k];
                        if (c->op == IR_COPY && c->dst == in->a && c->a == in->dst)
                            ok = 1;
                    }
                    if (ok) { iv = in->a; step_i = i; break; }
                }
            }
            if (iv < 0 || step_i == (size_t)-1) continue;

            int pre = -1;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb != (int)latch) { pre = pb; break; }
            }
            if (pre < 0) continue;

            size_t init_i = (size_t)-1;
            int64_t init_val = 0;
            for (size_t i = cfg.blocks[pre].start; i < cfg.blocks[pre].end; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_COPY && in->dst == iv && in->a >= 0 && in->a < nv
                    && is_const[in->a]) {
                    init_i = i; init_val = cval[in->a];
                } else if (in->op == IR_CONST && in->dst == iv) {
                    init_i = i; init_val = in->imm;
                }
            }
            if (init_i == (size_t)-1) continue;

            char *in_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_loop, 0, cfg.num ? cfg.num : 1);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int grew = 1;
            while (grew) {
                grew = 0;
                for (size_t x = 0; x < cfg.num; x++) {
                    if (in_loop[x] || !domtree_dominates(&dt, header, (int)x))
                        continue;
                    for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++)
                        if (in_loop[cfg.blocks[x].succs[ps]]) {
                            in_loop[x] = 1; grew = 1; break;
                        }
                }
            }

            /* Collect every LT/GE of (peel iv) vs const Bound. */
            size_t *cmp_is = NULL;
            int ncmp = 0, cmp_cap = 0;
            int64_t bound = 0;
            int have_bound = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *in = &fn->insts.data[i];
                if ((in->op != IR_LT && in->op != IR_GE) || in->is_float) continue;
                IRValue lhs = in->a;
                int peel = 0;
                while (lhs >= 0 && lhs < nv && lhs != iv && peel++ < 4
                       && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                    const IRInst *d = &fn->insts.data[udef[lhs]];
                    if (d->op != IR_COPY) break;
                    lhs = d->a;
                }
                if (lhs != iv) continue;
                if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                if (!have_bound) { bound = cval[in->b]; have_bound = 1; }
                else if (cval[in->b] != bound) continue;
                if (ncmp >= cmp_cap) {
                    cmp_cap = cmp_cap ? cmp_cap * 2 : 4;
                    cmp_is = xrealloc(cmp_is, (size_t)cmp_cap * sizeof(size_t));
                }
                cmp_is[ncmp++] = i;
            }
            if (!have_bound || ncmp == 0 || bound <= init_val) {
                free(cmp_is); free(in_loop); continue;
            }

            size_t bias_i = (size_t)-1;
            int64_t bias_c = 0;
            for (size_t b = 0; b < cfg.num; b++) {
                if (!in_loop[b]) continue;
                for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++) {
                    IRInst *in = &fn->insts.data[i];
                    if (in->op != IR_ADD || in->is_float) continue;
                    IRValue base = in->a;
                    int peel = 0;
                    while (base >= 0 && base < nv && base != iv && peel++ < 4
                           && udef[base] >= 0 && def_cnt[base] == 1) {
                        const IRInst *d = &fn->insts.data[udef[base]];
                        if (d->op != IR_COPY) break;
                        base = d->a;
                    }
                    if (base != iv) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    int64_t c = cval[in->b];
                    if (c == 0 || c == 1) continue;
                    if (i == step_i) continue;
                    if (in->dst < 0 || def_cnt[in->dst] != 1) continue;
                    if (bias_i == (size_t)-1 || (c > 0 && c > bias_c)
                        || (c < 0 && (-c) > (bias_c < 0 ? -bias_c : bias_c))) {
                        bias_i = i;
                        bias_c = c;
                    }
                }
            }
            if (bias_i == (size_t)-1 || bias_c == 0) {
                free(cmp_is); free(in_loop); continue;
            }

            int safe = 1;
            for (size_t i = 0; i < fn->insts.len && safe; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_LABEL || in->op == IR_BR) continue;
                if (in->dst == iv && in->op == IR_COPY) continue;
                if (in->dst == iv && in->op == IR_CONST) continue;
                int uses_iv = 0;
                if (in->op != IR_ADDR && in->a == iv) uses_iv = 1;
                if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                    && in->b == iv) uses_iv = 1;
                if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == iv)
                    uses_iv = 1;
                if (in->op == IR_CALL || in->op == IR_ASM) {
                    if (in->op == IR_CALL && in->call_callee == iv) uses_iv = 1;
                    for (int k = 0; k < in->call_nargs; k++)
                        if (in->call_args[k] == iv) uses_iv = 1;
                }
                if (!uses_iv) continue;
                if (i == bias_i || i == step_i) continue;
                int is_cmp = 0;
                for (int c = 0; c < ncmp; c++)
                    if (cmp_is[c] == i) { is_cmp = 1; break; }
                if (is_cmp) continue;
                if (in->op == IR_COPY && in->a == iv && in->dst >= 0
                    && def_cnt[in->dst] == 1) {
                    IRInst *bias = &fn->insts.data[bias_i];
                    if (bias->op == IR_ADD && bias->a == in->dst)
                        continue;
                }
                safe = 0;
            }
            if (!safe) { free(cmp_is); free(in_loop); continue; }

            int64_t new_init = init_val + bias_c;
            int64_t new_bound = bound + bias_c;
            int w = opt_val_width(fn, iv);
            int u = opt_val_unsigned(fn, iv);

            IRValue kc_init = o1_insert_const(fn, new_init, w, u, fn->loc, init_i);
            /* Everything at/after init_i shifted +1. */
            size_t shift_after = init_i;
            size_t init_i2 = init_i + 1;
            size_t bias_i2 = bias_i + (bias_i >= shift_after ? 1 : 0);
            for (int c = 0; c < ncmp; c++)
                if (cmp_is[c] >= shift_after) cmp_is[c]++;

            IRInst *init_ins = &fn->insts.data[init_i2];
            if (init_ins->op == IR_COPY && init_ins->dst == iv)
                init_ins->a = kc_init;
            else if (init_ins->op == IR_CONST && init_ins->dst == iv)
                init_ins->imm = new_init;
            else {
                free(cmp_is); free(in_loop); break;
            }

            /* Insert bound const before the first compare; rewrite all. */
            size_t first_cmp = cmp_is[0];
            for (int c = 1; c < ncmp; c++)
                if (cmp_is[c] < first_cmp) first_cmp = cmp_is[c];
            IRValue kc_bound = o1_insert_const(fn, new_bound, w, u, fn->loc, first_cmp);
            bias_i2 += (bias_i2 >= first_cmp ? 1 : 0);
            for (int c = 0; c < ncmp; c++)
                if (cmp_is[c] >= first_cmp) cmp_is[c]++;

            for (int c = 0; c < ncmp; c++) {
                IRInst *cp = &fn->insts.data[cmp_is[c]];
                if ((cp->op == IR_LT || cp->op == IR_GE))
                    cp->b = kc_bound;
            }

            IRInst *bias = &fn->insts.data[bias_i2];
            if (bias->op == IR_ADD) {
                IRValue y = bias->dst;
                /* Rewrite every use of y to iv, then delete the ADD.
                 * Do not leave a COPY onto iv (extra mid-loop def breaks RA). */
                for (size_t ui = 0; ui < fn->insts.len; ui++) {
                    if (ui == bias_i2) continue;
                    IRInst *u = &fn->insts.data[ui];
                    if (u->a == y) u->a = iv;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == y)
                        u->b = iv;
                    if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == y)
                        u->c = iv;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        if (u->op == IR_CALL && u->call_callee == y)
                            u->call_callee = iv;
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == y) u->call_args[k] = iv;
                    }
                }
                                memmove(&fn->insts.data[bias_i2], &fn->insts.data[bias_i2 + 1],
                        (fn->insts.len - bias_i2 - 1) * sizeof(IRInst));
                fn->insts.len--;
                changed = 1;
            }
            free(cmp_is);
            free(in_loop);
            break;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}


/* IV canon lite (gcc -ftree-loop-ivcanon): rewrite `i = i + 1` where the
 * addend is CONST 1 already canonical; fold `i = 1 + i` to `i = i + 1`
 * so later IV-SR sees a uniform shape. */
static int opt_ivcanon(IRFunction *fn) {
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_ADD || in->is_float) continue;
        /* CONST on the left: swap to place IV on the left. */
        /* We need const info — rebuild lightly. */
    }
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op != IR_ADD || in->is_float) continue;
        if (in->a >= 0 && in->a < nv && is_const[in->a]
            && in->b >= 0 && in->b < nv && !is_const[in->b]) {
            IRValue t = in->a;
            in->a = in->b;
            in->b = t;
            changed = 1;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    return changed;
}

/* Trip-count loop → countdown (gcc ivcanon/doloop); non-empty single-block OK.
 * When a natural loop's only real work is `iv = iv + 1` with a const trip
 * count and the IV is otherwise unused, rewrite to `iv = N; iv = iv - 1;
 * cmp/jne` shape so codegen can emit sub/jne like gcc -O1. */
static int opt_empty_loop_countdown(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 6 || fn_has_nonlocal_cf(fn)) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t ui = 0; ui < fn->insts.len; ui++) {
        const IRInst *u = &fn->insts.data[ui];
        if (u->op == IR_LABEL || u->op == IR_BR || u->op == IR_DBG_VALUE) continue;
        if (u->op != IR_ADDR && u->a >= 0 && u->a < nv) use_cnt[u->a]++;
        if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
            && u->b >= 0 && u->b < nv) use_cnt[u->b]++;
        if ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c >= 0 && u->c < nv)
            use_cnt[u->c]++;
    }

    /* Pre-find a sole-def CONST 0 width-4 to retarget compares. */
    int zero_v = -1;
    for (int v = 0; v < nv; v++) {
        if (is_const[v] && cval[v] == 0 && def_cnt[v] == 1
            && !opt_val_float(fn, v) && opt_val_width(fn, v) == 4) {
            zero_v = v;
            break;
        }
    }

    int changed = 0;
    for (size_t latch = 0; latch < cfg.num && !changed; latch++) {
        for (size_t s = 0; s < cfg.blocks[latch].num_succs && !changed; s++) {
            int header = cfg.blocks[latch].succs[s];
            if (header < 0 || (size_t)header >= cfg.num) continue;
            if (!domtree_dominates(&dt, header, (int)latch)) continue;
            if (cfg.blocks[header].num_preds < 2) continue;

            int pre = -1, n_out = 0;
            for (size_t p = 0; p < cfg.blocks[header].num_preds; p++) {
                int pb = cfg.blocks[header].preds[p];
                if (pb == (int)latch) continue;
                pre = pb;
                n_out++;
            }
            if (n_out != 1 || pre < 0) continue;

            char *in_loop = xmalloc(cfg.num);
            memset(in_loop, 0, cfg.num);
            in_loop[header] = 1;
            in_loop[latch] = 1;
            int *stk = xmalloc(cfg.num * sizeof(int));
            size_t sp = 0;
            stk[sp++] = (int)latch;
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int p = cfg.blocks[cur].preds[pi];
                    if (p < 0 || (size_t)p >= cfg.num || in_loop[p]) continue;
                    if (p == pre) continue;
                    in_loop[p] = 1;
                    stk[sp++] = p;
                }
            }
            free(stk);

            IRValue iv = -1, nxt = -1;
            int add_i = -1, copy_i = -1;
            for (size_t i = cfg.blocks[latch].start;
                 i < cfg.blocks[latch].end; i++) {
                IRInst *cp = &fn->insts.data[i];
                if (cp->op != IR_COPY || cp->dst < 0 || cp->dst >= nv) continue;
                if (def_cnt[cp->dst] < 2 || opt_val_float(fn, cp->dst)) continue;
                if (opt_val_width(fn, cp->dst) != 4) continue;
                IRValue cand_iv = cp->dst;
                IRValue cand_nxt = cp->a;
                if (cand_nxt < 0 || cand_nxt >= nv || udef[cand_nxt] < 0) continue;
                IRInst *ad = &fn->insts.data[udef[cand_nxt]];
                if (ad->op != IR_ADD || ad->is_float) continue;
                int64_t st = 0;
                if (ad->a == cand_iv && ad->b >= 0 && ad->b < nv && is_const[ad->b])
                    st = cval[ad->b];
                else if (ad->b == cand_iv && ad->a >= 0 && ad->a < nv
                         && is_const[ad->a])
                    st = cval[ad->a];
                else
                    continue;
                if (st != 1) continue;
                iv = cand_iv;
                nxt = cand_nxt;
                add_i = udef[cand_nxt];
                copy_i = (int)i;
                break;
            }
            if (iv < 0) { free(in_loop); continue; }

            int64_t init = -1;
            int init_const_i = -1;
            for (size_t j = cfg.blocks[pre].start; j < cfg.blocks[pre].end; j++) {
                IRInst *in = &fn->insts.data[j];
                if (in->op == IR_COPY && in->dst == iv && in->a >= 0
                    && in->a < nv && is_const[in->a] && cval[in->a] == 0
                    && def_cnt[in->a] == 1 && udef[in->a] >= 0) {
                    init = 0;
                    init_const_i = udef[in->a];
                } else if (in->op == IR_CONST && in->dst == iv && in->imm == 0
                           && def_cnt[iv] >= 1) {
                    init = 0;
                    init_const_i = (int)j;
                }
            }
            if (init != 0 || init_const_i < 0) { free(in_loop); continue; }

            int cmp_i = -1, cbr_i = -1;
            int64_t bound = -1;
            int bound_const_i = -1;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t ci = cfg.blocks[bi].start; ci < cfg.blocks[bi].end; ci++) {
                    IRInst *in = &fn->insts.data[ci];
                    if ((in->op != IR_LT && in->op != IR_NE) || in->is_float)
                        continue;
                    IRValue lhs = in->a;
                    int peel = 0;
                    while (lhs >= 0 && lhs < nv && lhs != iv && lhs != nxt
                           && peel++ < 4 && udef[lhs] >= 0 && def_cnt[lhs] == 1) {
                        const IRInst *d = &fn->insts.data[udef[lhs]];
                        if (d->op != IR_COPY) break;
                        lhs = d->a;
                    }
                    if (lhs != iv && lhs != nxt) continue;
                    if (in->b < 0 || in->b >= nv || !is_const[in->b]) continue;
                    int64_t b = cval[in->b];
                    if (b <= 0 || b > 0x7fffffffLL) continue;
                    int linked = 0;
                    for (size_t j = ci + 1; j < fn->insts.len && j < ci + 6; j++) {
                        IRInst *cbr = &fn->insts.data[j];
                        if (cbr->op == IR_CBR && cbr->a == in->dst) {
                            linked = 1;
                            cbr_i = (int)j;
                            break;
                        }
                        if (cbr->op != IR_COPY && cbr->op != IR_CONST) break;
                    }
                    if (!linked) continue;
                    cmp_i = (int)ci;
                    bound = b;
                    if (def_cnt[in->b] == 1 && udef[in->b] >= 0)
                        bound_const_i = udef[in->b];
                    break;
                }
                if (cmp_i >= 0) break;
            }
            if (cmp_i < 0 || bound < 1) { free(in_loop); continue; }

            /* Need a way to express `!= 0`: mutate sole-use bound CONST, or
             * retarget to an existing sole-def zero CONST. */
            if (bound_const_i < 0 && zero_v < 0) { free(in_loop); continue; }

            /* Non-empty body OK if IV is trip-only and the loop is a single
             * block (header==latch).  Multi-block non-empty forms have been
             * observed to miscompile stage2 when rewritten. */
            int empty_ok = 1;
            int trip_only = 1;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (!in_loop[bi]) continue;
                for (size_t i = cfg.blocks[bi].start; i < cfg.blocks[bi].end; i++) {
                    const IRInst *in = &fn->insts.data[i];
                    if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
                        || in->op == IR_DBG_VALUE || in->op == IR_CONST) {
                        /* A non-exit CBR condition reading the IV also
                         * observes iteration values the rewrite inverts. */
                        if (in->op == IR_CBR && (int)i != cbr_i) {
                            IRValue pa = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                            if (pa == iv || pa == nxt) trip_only = 0;
                        }
                        continue;
                    }
                    if ((int)i == add_i || (int)i == copy_i || (int)i == cmp_i
                        || (int)i == cbr_i)
                        continue;
                    /* A COPY of iv/nxt in the body is a read of the IV
                     * (e.g. a loop-promoted global assigned from it each
                     * iteration): the countdown rewrite would change the
                     * values it observes.  Peel copies when comparing. */
                    if (in->op == IR_COPY) {
                        IRValue pa = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                        if (pa == iv || pa == nxt) trip_only = 0;
                        continue;
                    }
                    if (in->op == IR_LT || in->op == IR_NE || in->op == IR_EQ) {
                        /* Body compares reading the IV (e.g. i == K to pick
                         * a store value) observe iteration values the
                         * countdown inverts; only the exit compare is OK. */
                        IRValue pa = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                        IRValue pb = o1_peel_copy(fn, in->b, udef, def_cnt, nv, 4);
                        if (pa == iv || pa == nxt || pb == iv || pb == nxt)
                            trip_only = 0;
                        continue;
                    }
                    empty_ok = 0;
                    /* Body op: must not read iv/nxt for trip-only. */
                    {
                        IRValue pa = o1_peel_copy(fn, in->a, udef, def_cnt, nv, 4);
                        IRValue pb = o1_peel_copy(fn, in->b, udef, def_cnt, nv, 4);
                        IRValue pc = o1_peel_copy(fn, in->c, udef, def_cnt, nv, 4);
                        if (in->op != IR_ADDR && (pa == iv || pa == nxt))
                            trip_only = 0;
                        if (in->op != IR_CALL && in->op != IR_ASM
                            && (pb == iv || pb == nxt))
                            trip_only = 0;
                        if ((in->op == IR_SELECT || in->op == IR_RETURN)
                            && (pc == iv || pc == nxt))
                            trip_only = 0;
                        if (in->op == IR_CALL) {
                            for (int k = 0; k < in->call_nargs; k++) {
                                IRValue pk = o1_peel_copy(fn, in->call_args[k],
                                                          udef, def_cnt, nv, 4);
                                if (pk == iv || pk == nxt)
                                    trip_only = 0;
                            }
                        }
                    }
                }
            }
            /* trip_only is required unconditionally: an "empty" body can
             * still observe the IV through COPYs (loop-promoted globals
             * assigned from it), and countdown inverts those values. */
            if (!trip_only) { free(in_loop); continue; }
            if (!empty_ok && header != (int)latch) {
                free(in_loop); continue;
            }

            int iv_escapes = 0;
            for (size_t i = 0; i < fn->insts.len && !iv_escapes; i++) {
                int ib = -1;
                for (size_t b = 0; b < cfg.num; b++) {
                    if (i >= cfg.blocks[b].start && i < cfg.blocks[b].end) {
                        ib = (int)b; break;
                    }
                }
                if (ib >= 0 && in_loop[ib]) continue;
                const IRInst *in = &fn->insts.data[i];
                if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                    continue;
                if (in->op != IR_ADDR && in->a == iv) iv_escapes = 1;
                if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                    && in->b == iv) iv_escapes = 1;
                if ((in->op == IR_SELECT || in->op == IR_RETURN) && in->c == iv)
                    iv_escapes = 1;
                if (in->op == IR_CALL) {
                    for (int k = 0; k < in->call_nargs; k++)
                        if (in->call_args[k] == iv) iv_escapes = 1;
                }
            }
            if (iv_escapes) { free(in_loop); continue; }

            /* Apply rewrite: init=N; latch `iv = iv - 1`; compare iv != 0.
             * Refuse to mutate a CONST that still has other uses. */
            {
                IRInst *ic = &fn->insts.data[init_const_i];
                if (ic->op != IR_CONST || ic->dst < 0 || ic->dst >= nv
                    || use_cnt[ic->dst] != 1) {
                    free(in_loop); continue;
                }
                ic->imm = bound;
            }
            {
                IRInst *ad = &fn->insts.data[add_i];
                IRValue step_v = -1;
                if (ad->b >= 0 && ad->b < nv && is_const[ad->b]
                    && cval[ad->b] == 1)
                    step_v = ad->b;
                else if (ad->a >= 0 && ad->a < nv && is_const[ad->a]
                         && cval[ad->a] == 1)
                    step_v = ad->a;
                if (step_v < 0) { free(in_loop); continue; }
                ad->op = IR_SUB;
                ad->dst = iv; /* redefine iv; nxt becomes dead */
                ad->a = iv;
                ad->b = step_v;
            }
            {
                /* Remove latch COPY (iv already redefined by SUB). Compact
                 * later via a tombstone: rewrite to IR_BR to next label is
                 * messy; emit a dead CONST def of a fresh unused — simpler:
                 * change COPY into a LABEL-less no-op by making it IR_DBG_VALUE
                 * with no effect, or delete by shifting. Delete now. */
                opt_free_inst_aux(&fn->insts.data[copy_i]);
                for (size_t wi = (size_t)copy_i + 1; wi < fn->insts.len; wi++)
                    fn->insts.data[wi - 1] = fn->insts.data[wi];
                fn->insts.len--;
                if (cmp_i > copy_i) cmp_i--;
                if (cbr_i > copy_i) cbr_i--;
                if (add_i > copy_i) add_i--;
                if (bound_const_i > copy_i) bound_const_i--;
                if (init_const_i > copy_i) init_const_i--;
                /* cfg indices stale but we return changed and rebuild next pass */
            }
            {
                IRInst *cmp = &fn->insts.data[cmp_i];
                cmp->a = iv;
                cmp->op = IR_NE;
                int ok = 0;
                if (bound_const_i >= 0 && bound_const_i < (int)fn->insts.len) {
                    IRInst *bc = &fn->insts.data[bound_const_i];
                    if (bc->op == IR_CONST && bc->dst >= 0 && bc->dst < nv
                        && use_cnt[bc->dst] == 1) {
                        bc->imm = 0;
                        ok = 1;
                    }
                }
                if (!ok && zero_v >= 0) {
                    cmp->b = zero_v;
                    ok = 1;
                }
                if (!ok) { free(in_loop); continue; }
            }
            changed = 1;
            free(in_loop);
        }
    }
    free(use_cnt); free(def_cnt); free(udef); free(is_const); free(cval);
    domtree_free(&dt); cfg_free(&cfg);
    return changed;
}


/* Lifetime DSE: delete a STORE to an alloca that is overwritten by another
 * STORE to the same slot with no intervening LOAD (gcc -flifetime-dse). */
static int opt_lifetime_dse(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 2) return 0;
    int *udef = xmalloc((size_t)nv * sizeof(int));
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    char *dead = xmalloc(fn->insts.len);
    memset(dead, 0, fn->insts.len);
    int changed = 0;

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *s0 = &fn->insts.data[i];
        if (s0->op != IR_STORE && s0->op != IR_STORE_PTR) continue;
        if (s0->is_volatile || s0->a < 0) continue;
        /* Same-block kill: later store to same addr before any load/call. */
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            IRInst *s1 = &fn->insts.data[j];
            if (s1->op == IR_LABEL || s1->op == IR_BR || s1->op == IR_CBR
                || s1->op == IR_RETURN || s1->op == IR_CALL || s1->op == IR_ASM)
                break;
            if ((s1->op == IR_LOAD || s1->op == IR_LOAD_PTR) && s1->a == s0->a)
                break;
            if ((s1->op == IR_STORE || s1->op == IR_STORE_PTR)
                && s1->a == s0->a && !s1->is_volatile
                && s1->width == s0->width) {
                dead[i] = 1;
                changed = 1;
                break;
            }
        }
    }
    if (changed) {
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (dead[i]) {
                opt_free_inst_aux(&fn->insts.data[i]);
                continue;
            }
            if (w != i) fn->insts.data[w] = fn->insts.data[i];
            w++;
        }
        fn->insts.len = w;
    }
    free(dead); free(udef); free(def_cnt);
    return changed;
}

/* DSE stores to file-scope `static` objects that are never loaded in the
 * module and whose address does not escape (gcc -fdse on locals/statics).
 * GADDR may feed ADD/COPY for an offsetted STORE; that is not an escape. */
static int opt_gaddr_only_store_chain(const IRFunction *fn, const int *udef,
                                      int nv, IRValue v, int depth) {
    if (v < 0 || v >= nv || depth > 6) return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        int uses = 0;
        if (in->op != IR_ADDR && in->a == v) uses = 1;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM && in->b == v)
            uses = 1;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c == v) uses = 1;
        if (in->op == IR_RETURN && in->d == v) uses = 1;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee == v) return 0;
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] == v) return 0;
        }
        if (!uses) continue;
        if (in->op == IR_STORE_PTR && in->a == v)
            continue; /* store address — ok */
        if (in->op == IR_LOAD_PTR && in->a == v)
            return 0; /* loaded */
        if ((in->op == IR_COPY || in->op == IR_ADD || in->op == IR_SUB)
            && in->dst >= 0) {
            /* Pointer bump / copy: require all further uses also ok. */
            if (!opt_gaddr_only_store_chain(fn, udef, nv, in->dst, depth + 1))
                return 0;
            continue;
        }
        return 0;
    }
    return 1;
}

static int opt_dse_unloaded_static(IRModule *ir) {
    if (!ir) return 0;
    int changed = 0;
    for (size_t gi = 0; gi < ir->globals.len; gi++) {
        IRGlobal *g = &ir->globals.data[gi];
        if (!g->name || !g->is_static || g->is_tls || g->is_weak || g->is_used)
            continue;
        /* Skip if any function loads it or lets the address escape. */
        int ok = 1;
        for (size_t fi = 0; fi < ir->functions.len && ok; fi++) {
            IRFunction *fn = &ir->functions.data[fi];
            int nv = fn->next_value_id;
            if (nv <= 0) continue;
            int *def_cnt = xmalloc((size_t)nv * sizeof(int));
            int *udef = xmalloc((size_t)nv * sizeof(int));
            opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
            for (size_t i = 0; i < fn->insts.len && ok; i++) {
                IRInst *in = &fn->insts.data[i];
                if ((in->op == IR_GADDR || in->op == IR_GADDR_TLS)
                    && in->call_name && strcmp(in->call_name, g->name) == 0) {
                    if (in->op == IR_GADDR_TLS || in->dst < 0
                        || !opt_gaddr_only_store_chain(fn, udef, nv, in->dst, 0))
                        ok = 0;
                }
            }
            free(def_cnt); free(udef);
        }
        if (!ok) continue;
        /* Delete STORE_PTRs to this never-loaded static:
         *  - any store inside a natural loop
         *  - post-loop stores of a non-constant (gcc shrink_wrap `g=acc`)
         * Keep post-loop constant stores: move-loop-stores often leaves an
         * invariant STORE at the exit that should remain (store_motion). */
        for (size_t fi = 0; fi < ir->functions.len; fi++) {
            IRFunction *fn = &ir->functions.data[fi];
            int nv = fn->next_value_id;
            if (nv <= 0 || fn->insts.len == 0) continue;
            int *def_cnt = xmalloc((size_t)nv * sizeof(int));
            int *udef = xmalloc((size_t)nv * sizeof(int));
            char *is_const = xmalloc((size_t)nv);
            int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
            opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
            CFG cfg;
            cfg_build(&cfg, &fn->insts);
            DomTree dt;
            domtree_build_idom(&dt, &cfg);
            char *in_any_loop = xmalloc(cfg.num ? cfg.num : 1);
            memset(in_any_loop, 0, cfg.num ? cfg.num : 1);
            for (size_t latch = 0; latch < cfg.num; latch++) {
                for (size_t s = 0; s < cfg.blocks[latch].num_succs; s++) {
                    int header = cfg.blocks[latch].succs[s];
                    if (!domtree_dominates(&dt, header, (int)latch)) continue;
                    in_any_loop[header] = 1;
                    in_any_loop[latch] = 1;
                    int grew = 1;
                    while (grew) {
                        grew = 0;
                        for (size_t x = 0; x < cfg.num; x++) {
                            if (in_any_loop[x] || !domtree_dominates(&dt, header, (int)x))
                                continue;
                            for (size_t ps = 0; ps < cfg.blocks[x].num_succs; ps++) {
                                if (in_any_loop[cfg.blocks[x].succs[ps]]) {
                                    in_any_loop[x] = 1;
                                    grew = 1;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
            for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
            for (size_t b = 0; b < cfg.num; b++)
                for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
                    inst_blk[i] = (int)b;
            char *dead = xmalloc(fn->insts.len);
            memset(dead, 0, fn->insts.len);
            int local_ch = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *st = &fn->insts.data[i];
                if (st->op != IR_STORE_PTR || st->is_volatile) continue;
                int sb = inst_blk[i];
                if (sb < 0) continue;
                MemKey k;
                mem_decompose_ptr(fn, udef, is_const, cval, st->a, &k);
                if (!(k.obj_kind == 1 && k.gname && strcmp(k.gname, g->name) == 0))
                    continue;
                if (in_any_loop[sb]) {
                    dead[i] = 1; local_ch = 1; continue;
                }
                /* Post-loop: drop non-const stores only. */
                if (st->b >= 0 && st->b < nv && !is_const[st->b]) {
                    dead[i] = 1; local_ch = 1;
                }
            }
            free(inst_blk); free(in_any_loop);
            domtree_free(&dt); cfg_free(&cfg);
            if (local_ch) {
                size_t w = 0;
                for (size_t i = 0; i < fn->insts.len; i++) {
                    if (dead[i]) {
                        opt_free_inst_aux(&fn->insts.data[i]);
                        continue;
                    }
                    if (w != i) fn->insts.data[w] = fn->insts.data[i];
                    w++;
                }
                fn->insts.len = w;
                changed = 1;
            }
            free(dead); free(def_cnt); free(udef); free(is_const); free(cval);
        }
    }
    return changed;
}

/* True when `sym` appears in GNU asm template `tmpl` as a C identifier
 * token (not a substring of a longer identifier). */
static int opt_asm_mentions_sym(const char *tmpl, const char *sym) {
    if (!tmpl || !sym || !sym[0]) return 0;
    size_t n = strlen(sym);
    for (const char *p = tmpl; *p; p++) {
        if ((unsigned char)p[0] != (unsigned char)sym[0]) continue;
        if (strncmp(p, sym, n) != 0) continue;
        if (p > tmpl) {
            unsigned char c = (unsigned char)p[-1];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                || (c >= '0' && c <= '9') || c == '_')
                continue;
        }
        {
            unsigned char r = (unsigned char)p[n];
            if ((r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z')
                || (r >= '0' && r <= '9') || r == '_')
                continue;
        }
        return 1;
    }
    return 0;
}

/* Does `fn` reference symbol `sym` via CALL/FADDR name or asm token? */
static int opt_fn_refs_sym(const IRFunction *fn, const char *sym) {
    if (!fn || !sym) return 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if ((in->op == IR_CALL || in->op == IR_FADDR) && in->call_name
            && strcmp(in->call_name, sym) == 0)
            return 1;
        if (in->op == IR_ASM && opt_asm_mentions_sym(in->call_name, sym))
            return 1;
    }
    return 0;
}

/* Module-level reference to `sym`, ignoring function `skip_fi` (self). */
static int opt_module_refs_sym(const IRModule *ir, const char *sym,
                               size_t skip_fi) {
    if (!ir || !sym) return 0;
    for (size_t fi = 0; fi < ir->functions.len; fi++) {
        if (fi == skip_fi) continue;
        if (opt_fn_refs_sym(&ir->functions.data[fi], sym))
            return 1;
    }
    for (size_t ai = 0; ai < ir->aliases.len; ai++) {
        const IRAlias *al = &ir->aliases.data[ai];
        if (al->name && strcmp(al->name, sym) == 0) return 1;
        if (al->target && strcmp(al->target, sym) == 0) return 1;
    }
    for (size_t gi = 0; gi < ir->globals.len; gi++) {
        const IRGlobal *g = &ir->globals.data[gi];
        for (int f = 0; f < g->num_fixups; f++) {
            const GlobalFixup *fx = &g->fixups[f];
            if (fx->sym && strcmp(fx->sym, sym) == 0) return 1;
            if (fx->sub && strcmp(fx->sub, sym) == 0) return 1;
        }
    }
    return 0;
}

/* Free one IRFunction's owned storage the same way ir_module_free does. */
static void opt_free_function_contents(IRFunction *fn) {
    if (!fn) return;
    free(fn->name);
    fn->name = NULL;
    for (size_t j = 0; j < fn->insts.len; j++)
        opt_free_inst_aux(&fn->insts.data[j]);
    free(fn->insts.data);
    fn->insts.data = NULL;
    fn->insts.len = 0;
    fn->insts.cap = 0;
    free(fn->value_width);
    free(fn->value_is_unsigned);
    free(fn->value_is_float);
    fn->value_width = NULL;
    fn->value_is_unsigned = NULL;
    fn->value_is_float = NULL;
    fn->value_meta_cap = 0;
    for (size_t d = 0; d < fn->num_dbg_vars; d++) {
        IRDebugVar *dv = &fn->dbg_vars[d];
        free(dv->name);
        free(dv->const_bytes);
        free(dv->struct_tag);
        for (int mi = 0; mi < dv->num_members; mi++)
            free(dv->members[mi].name);
        free(dv->members);
    }
    free(fn->dbg_vars);
    fn->dbg_vars = NULL;
    fn->num_dbg_vars = 0;
    fn->cap_dbg_vars = 0;
    if (fn->ra) {
        ra_result_free(fn->ra);
        fn->ra = NULL;
    }
    if (fn->ra_xmm) {
        ra_result_free(fn->ra_xmm);
        fn->ra_xmm = NULL;
    }
}

/* Drop unreferenced `static` functions after inlining (gcc unit-at-a-time).
 * Roots kept: non-static, main, used, weak, naked, ctor/dtor.  Iterate to a
 * fixed point so a static referenced only by another unused static goes too.
 * Must run before register allocation. */
static int opt_remove_unref_static(IRModule *ir) {
    if (!ir) return 0;
    int any = 0;
    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t fi = 0; fi < ir->functions.len; ) {
            IRFunction *fn = &ir->functions.data[fi];
            if (!fn->is_static || !fn->name
                || fn->is_used || fn->is_weak || fn->is_naked
                || fn->is_constructor || fn->is_destructor
                || strcmp(fn->name, "main") == 0) {
                fi++;
                continue;
            }
            if (opt_module_refs_sym(ir, fn->name, fi)) {
                fi++;
                continue;
            }
            opt_free_function_contents(fn);
            if (fi + 1 < ir->functions.len) {
                memmove(&ir->functions.data[fi],
                        &ir->functions.data[fi + 1],
                        (ir->functions.len - fi - 1) * sizeof(IRFunction));
            }
            ir->functions.len--;
            changed = 1;
            any = 1;
        }
    }
    return any;
}


/* Allocation DCE: remove ALLOCA whose address is never used
 * (gcc -fallocation-dce).  Unpinned (bytes==0) and pinned frame slots
 * are both fair game when nothing references the address — leftover
 * temps after aggregate-copy bypass still reserved omit-fp prologue
 * space (agg_copy sub $0x10 with no %rsp access).  IR_ADDR.a is a use:
 * dropping a live &local would leave a dangling ADDR. */
static int opt_allocation_dce(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    char *used = xmalloc((size_t)nv);
    memset(used, 0, (size_t)nv);
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA) continue;
        if (in->a >= 0 && in->a < nv) used[in->a] = 1;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv) used[in->b] = 1;
        if ((in->op == IR_RETURN || in->op == IR_SELECT) && in->c >= 0 && in->c < nv)
            used[in->c] = 1;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->call_callee >= 0 && in->call_callee < nv) used[in->call_callee] = 1;
            for (int k = 0; k < in->call_nargs; k++)
                if (in->call_args[k] >= 0 && in->call_args[k] < nv)
                    used[in->call_args[k]] = 1;
        }
    }
    int changed = 0;
    size_t w = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv && !used[in->dst]) {
            changed = 1;
            continue;
        }
        if (w != i) fn->insts.data[w] = *in;
        w++;
    }
    fn->insts.len = w;
    free(used);
    return changed;
}

/* Auto-inc/dec lite (gcc -fauto-inc-dec): fold `p = p + c; STORE/LOAD [p]`
 * where the add has a single use into an addressing form by keeping the
 * add but marking nothing — on x86 the real win is recognizing
 * `STORE [p]; p = p + c` (post-inc) and swapping to use the pre-add
 * address when c is const and p has one store use then one add.
 * Transform:  st [p]=v; p2 = p + c  (p2 replaces later uses of p's slot)
 * already natural.  Here:  p2 = p + c; st [p2]=v  with sole use of p2 in st
 * -> st [p + c] via rewriting store addr to an LEA-able ADD kept once.
 * Practical: if ADD's only use is LOAD_PTR/STORE_PTR base, leave as-is
 * (codegen already folds).  Instead fold `p2 = p + 1; use p2; use p2`
 * when two mem ops can share — skip.
 * Do: rewrite `t = p + c; q = t + d` already in forwprop.
 * Implement post-inc sink: `st [p]; t = p + c` where t is the only later
 * def of the induction — no IR change needed.
 * Real transform: `LOAD/STORE [p]; p = p + c` with p unique — move ADD
 * before mem and switch mem to use new value only if pre-inc semantics
 * match.  Pre-inc: `p = p + c; mem [p]` is already canonical.
 * Convert post-inc IR `mem [p]; p2 = COPY p; p3 = p2 + c` patterns from
 * frontend — too frontend-specific.
 * Minimal useful: combine `GEP/ADD` chains already done.
 * Here implement: if we see STORE_PTR a=p; then ADD dst=p_next, a=p, b=const
 * and p has no other uses between, leave it (post-inc form for codegen).
 * Add IR hint: none.  Return 0 unless we can turn
 *   t = ADD p, c; ST [t]  into keeping t.
 * Actually do: when `t = p + c` has use_count==1 and that use is LOAD/STORE
 * base, and c is 1/-1/size, this already lowers well.
 * Return a no-op counter for now via pointer strength: fold
 * `t = p + (i << k)` when i is IV — out of scope.
 *
 * Concrete: merge `p = p + c1; p = p + c2` into `p = p + (c1+c2)` when
 * the middle p has one use. */
static int opt_auto_inc_dec(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR) continue;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv) use_cnt[in->b]++;
    }
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *a1 = &fn->insts.data[i];
        if (a1->op != IR_ADD || a1->is_float) continue;
        if (a1->dst < 0 || use_cnt[a1->dst] != 1) continue;
        if (a1->b < 0 || a1->b >= nv || !is_const[a1->b]) continue;
        /* Find the sole use. */
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            IRInst *a2 = &fn->insts.data[j];
            if (a2->op == IR_ADD && !a2->is_float && a2->a == a1->dst
                && a2->b >= 0 && a2->b < nv && is_const[a2->b]
                && a2->width == a1->width) {
                int64_t sum = cval[a1->b] + cval[a2->b];
                int w = a1->width ? a1->width : 8;
                if (w == 4) sum = (int64_t)(int32_t)sum;
                IRValue base = a1->a;
                int64_t abs_c = sum < 0 ? -sum : sum;
                /* Fresh CONST only — linear-index reuse is not dominance-safe. */
                IRValue kc = o1_insert_const(fn, abs_c, a2->width, a2->is_unsigned,
                                             a2->loc, j);
                a2 = &fn->insts.data[j + 1];
                a2->op = (sum >= 0) ? IR_ADD : IR_SUB;
                a2->a = base;
                a2->b = kc;
                /* Kill a1 by turning into COPY of base (DCE later) if safe. */
                a1 = &fn->insts.data[i];
                a1->op = IR_COPY;
                a1->a = base;
                a1->b = -1;
                changed = 1;
                free(def_cnt); free(udef); free(is_const); free(cval); free(use_cnt);
                return 1;
            }
            if (a2->op == IR_LABEL || a2->op == IR_CBR || a2->op == IR_BR
                || a2->op == IR_CALL)
                break;
        }
    }
    free(def_cnt); free(udef); free(is_const); free(cval); free(use_cnt);
    return changed;
}

/* Reorder blocks for fallthrough (gcc -freorder-blocks): when a block ends
 * in CBR and the false target (imm in our IR? — CBR a, T=imm, F=b) is not
 * the next label, swap T/F and invert the condition so false fallthrough
 * matches layout... Our flat IR keeps labels; real layout is codegen order.
 * Here: if CBR's false label is not the immediately following label, but
 * true is, invert cmp so the common path falls through in linear emit.
 * IR_CBR: imm = true label, b = false label.  Codegen typically emits
 * jcc true; jmp false or fallthrough.  Invert when next label is true. */

/* True if block contains only LABEL / DBG_VALUE / BR (no side effects).
 * On success sets *br_lab to the BR target label (or -1 if no BR). */
static int o1_block_empty_br(const IRFunction *fn, const CFGBlock *b, int *br_lab) {
    int lab = -1;
    for (size_t i = b->start; i < b->end; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_DBG_VALUE) continue;
        if (in->op == IR_BR) {
            lab = (int)in->imm;
            /* only allow BR as the last non-debug insn */
            for (size_t k = i + 1; k < b->end; k++) {
                if (fn->insts.data[k].op != IR_DBG_VALUE) return 0;
            }
            if (br_lab) *br_lab = lab;
            return 1;
        }
        return 0;
    }
    if (br_lab) *br_lab = lab;
    return 1; /* empty fallthrough */
}



/* Remove CBR whose true and false targets are the same label, or whose
 * both arms are empty and branch to the same join (phiprop leftover), or
 * one arm is empty and transfers into the other (fallthrough or BR). */
static int opt_cbr_same_target(IRFunction *fn) {
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *cbr = &fn->insts.data[i];
        if (cbr->op != IR_CBR) continue;
        if ((int)cbr->imm == cbr->b) {
            cbr->op = IR_BR;
            cbr->a = -1;
            cbr->b = -1;
            changed = 1;
            break;
        }
    }
    if (changed) return 1;
    if (fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end == 0) continue;
        IRInst *cbr = &fn->insts.data[blk->end - 1];
        if (cbr->op != IR_CBR) continue;
        int t = cfg_find_label(&cfg, (int)cbr->imm);
        int f = cfg_find_label(&cfg, cbr->b);
        if (t < 0 || f < 0 || t == f) continue;
        int t_lab = -1, f_lab = -1;
        int te = o1_block_empty_br(fn, &cfg.blocks[t], &t_lab);
        int fe = o1_block_empty_br(fn, &cfg.blocks[f], &f_lab);
        int join = -1;
        if (te && fe) {
            /* Both arms empty: join is BR target, or the other arm if one
             * arm is BR-less fallthrough into the sibling. */
            if (t_lab >= 0 && f_lab >= 0 && t_lab == f_lab)
                join = t_lab;
            else if (t_lab < 0 && f_lab == (int)cbr->imm)
                join = (int)cbr->imm;
            else if (f_lab < 0 && t_lab == cbr->b)
                join = cbr->b;
            else if (t_lab == cbr->b && f_lab == (int)cbr->imm)
                join = t_lab;
            else if (t_lab < 0 && f_lab < 0
                     && cfg.blocks[t].end == cfg.blocks[f].start)
                join = cbr->b; /* empty true falls into false */
            else if (t_lab < 0 && f_lab < 0
                     && cfg.blocks[f].end == cfg.blocks[t].start)
                join = (int)cbr->imm; /* empty false falls into true */
            else if (t_lab < 0 && cfg.blocks[t].end == cfg.blocks[f].start)
                join = cbr->b;
            else if (f_lab < 0 && cfg.blocks[f].end == cfg.blocks[t].start)
                join = (int)cbr->imm;
        } else if (te && !fe) {
            /* Empty true transfers into false → both edges reach false. */
            if (t_lab < 0 && cfg.blocks[t].end == cfg.blocks[f].start)
                join = cbr->b;
            else if (t_lab == cbr->b)
                join = cbr->b;
        } else if (fe && !te) {
            /* Empty false transfers into true → both edges reach true. */
            if (f_lab < 0 && cfg.blocks[f].end == cfg.blocks[t].start)
                join = (int)cbr->imm;
            else if (f_lab == (int)cbr->imm)
                join = (int)cbr->imm;
        }
        if (join < 0) continue;
        cbr->op = IR_BR;
        cbr->a = -1;
        cbr->b = -1;
        cbr->imm = join;
        changed = 1;
    }
    cfg_free(&cfg);
    return changed;
}

/* Tail-duplicate a short loop latch into the predecessor that ends with
 * BR join, leaving the fallthrough pred to keep the original join.
 * Eliminates the cross-arm jmp (gcc -O1 reorder-blocks diamond shape). */
static int latch_join_op_ok(IROpcode op) {
    switch (op) {
    case IR_CONST: case IR_COPY:
    case IR_ADD: case IR_SUB: case IR_BAND: case IR_BOR: case IR_BXOR:
    case IR_SHL: case IR_SHR: case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_CBR: case IR_BR: case IR_LABEL: case IR_DBG_VALUE:
        return 1;
    default:
        return 0;
    }
}

static int opt_dup_latch_br(IRFunction *fn) {
    if (fn_has_nonlocal_cf(fn) || fn->insts.len == 0) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int nv = fn->next_value_id;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);

    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *jb = &cfg.blocks[bi];
        if (jb->num_preds != 2) continue;
        if (fn->insts.data[jb->start].op != IR_LABEL) continue;
        int jlbl = (int)fn->insts.data[jb->start].imm;
        if (fn->insts.data[jb->end - 1].op != IR_CBR) continue;

        size_t nreal = 0;
        int ok = 1;
        char *join_def = xmalloc((size_t)nv);
        memset(join_def, 0, (size_t)nv);
        for (size_t i = jb->start; i < jb->end; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_DBG_VALUE) continue;
            if (!latch_join_op_ok(in->op)) { ok = 0; break; }
            /* CONST/LABEL are free to clone; budget real ALU / CF only. */
            if (in->op != IR_CONST && in->op != IR_LABEL)
                nreal++;
            if (in->dst >= 0 && in->dst < nv && in->op != IR_COPY
                && in->op != IR_CONST)
                join_def[in->dst] = 1;
        }
        if (!ok || nreal < 3 || nreal > 24) { free(join_def); continue; }

        /* Temps defined in join (non-COPY) must not be used outside join. */
        for (size_t i = 0; i < fn->insts.len && ok; i++) {
            if (i >= jb->start && i < jb->end) continue;
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
                continue;
            if (in->op == IR_CBR) {
                if (in->a >= 0 && in->a < nv && join_def[in->a]) ok = 0;
                continue;
            }
            if (in->a >= 0 && in->a < nv && join_def[in->a]) ok = 0;
            if (in->b >= 0 && in->b < nv && join_def[in->b]) ok = 0;
        }
        free(join_def);
        if (!ok) continue;

        /* COPY dsts in join should be multi-def phi slots. */
        for (size_t i = jb->start + 1; i < jb->end - 1; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_COPY && in->dst >= 0 && in->dst < nv
                && def_cnt[in->dst] < 2) {
                ok = 0; break;
            }
        }
        if (!ok) continue;

        /* Find BR-pred and fallthrough-pred. */
        int br_pred = -1, fall_pred = -1;
        size_t br_idx = (size_t)-1;
        for (size_t pi = 0; pi < 2; pi++) {
            int p = jb->preds[pi];
            if (p < 0 || (size_t)p >= cfg.num) { ok = 0; break; }
            const CFGBlock *pb = &cfg.blocks[p];
            if (pb->end <= pb->start) { ok = 0; break; }
            IRInst *last = &fn->insts.data[pb->end - 1];
            if (last->op == IR_BR && (int)last->imm == jlbl) {
                br_pred = p;
                br_idx = pb->end - 1;
            } else if (pb->end == jb->start) {
                fall_pred = p;
            } else {
                ok = 0; break;
            }
        }
        if (!ok || br_pred < 0 || fall_pred < 0 || br_idx == (size_t)-1)
            continue;

        /* CBR true edge should be a backedge into the loop (header has a
         * path to this diamond). Require true label != join. */
        IRInst *jcbr = &fn->insts.data[jb->end - 1];
        if ((int)jcbr->imm == jlbl) continue;

        /* Rebuild: at br_idx, drop BR and splice a clone of join body. */
        IRInstArray out;
        out.cap = fn->insts.len + (jb->end - jb->start) + 4;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));

        IRValue *vmap = xmalloc((size_t)(fn->next_value_id
                                         + (int)(jb->end - jb->start) + 8)
                                * sizeof(IRValue));
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (i == br_idx) {
                /* Drop BR join; emit clone. */
                int nv0 = fn->next_value_id;
                for (int v = 0; v < nv0; v++) vmap[v] = v;
                for (size_t hi = jb->start + 1; hi < jb->end; hi++) {
                    const IRInst *hin = &fn->insts.data[hi];
                    if (hin->op == IR_DBG_VALUE || hin->op == IR_CBR
                        || hin->op == IR_BR)
                        continue;
                    if (hin->dst >= 0 && hin->op != IR_COPY) {
                        IRValue nd = fn->next_value_id++;
                        if (fn->next_value_id > nv0) {
                            vmap = xrealloc(vmap,
                                (size_t)fn->next_value_id * sizeof(IRValue));
                            nv0 = fn->next_value_id;
                        }
                        vmap[hin->dst] = nd;
                        opt_set_value_meta(fn, nd,
                                           opt_val_width(fn, hin->dst),
                                           opt_val_unsigned(fn, hin->dst),
                                           opt_val_float(fn, hin->dst));
                    }
                }
                int nvc = fn->next_value_id;
                for (size_t hi = jb->start + 1; hi < jb->end; hi++) {
                    IRInst hin = fn->insts.data[hi];
                    if (hin.op == IR_DBG_VALUE) continue;
                    if (hin.op == IR_CBR) {
                        if (hin.a >= 0 && hin.a < nvc) hin.a = vmap[hin.a];
                        /* imm and b are labels — leave alone */
                    } else if (hin.op == IR_BR) {
                        /* imm is label */
                    } else {
                        if (hin.op != IR_COPY && hin.dst >= 0 && hin.dst < nvc)
                            hin.dst = vmap[hin.dst];
                        if (hin.a >= 0 && hin.a < nvc) hin.a = vmap[hin.a];
                        if (hin.b >= 0 && hin.b < nvc) hin.b = vmap[hin.b];
                    }
                    hin.call_name = NULL;
                    hin.call_args = NULL;
                    hin.call_arg_on_stack = NULL;
                    hin.call_arg_nbytes = NULL;
                    hin.asm_constraints = NULL;
                    hin.asm_clobbers = NULL;
                    opt_push_inst(&out, hin);
                }
                continue; /* skip original BR */
            }
            opt_push_inst(&out, fn->insts.data[i]);
        }
        free(vmap);
        free(fn->insts.data);
        fn->insts = out;
        changed = 1;
    }
    free(def_cnt);
    free(udef);
    cfg_free(&cfg);
    return changed;
}




/* After latch-dup + diamond layout: if a constant-trip IV exits only when
 * (iv & mask) == k on one arm, the other arm's latch can never hit the
 * bound.  Replace that arm's CBR(header, exit) with BR header (gcc
 * freorder-blocks: hot arm is `inc; jmp header`).  Requires const init,
 * step, bound, and a header bit-test of the form (iv & mask) ==/!= k. */
static int opt_diamond_elide_impossible_exit(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn_has_nonlocal_cf(fn) || fn->insts.len < 8) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t hi = 0; hi < cfg.num && !changed; hi++) {
        const CFGBlock *hb = &cfg.blocks[hi];
        if (hb->end == 0 || hb->label < 0) continue;
        const IRInst *hcbr = &fn->insts.data[hb->end - 1];
        if (hcbr->op != IR_CBR) continue;
        int tlab = (int)hcbr->imm, flab = hcbr->b;
        int ti = cfg_find_label(&cfg, tlab);
        int fi = cfg_find_label(&cfg, flab);
        if (ti < 0 || fi < 0 || ti == (int)hi || fi == (int)hi) continue;
        const CFGBlock *tb = &cfg.blocks[ti];
        const CFGBlock *fb = &cfg.blocks[fi];
        if (tb->end == 0 || fb->end == 0) continue;
        const IRInst *tcbr = &fn->insts.data[tb->end - 1];
        const IRInst *fcbr = &fn->insts.data[fb->end - 1];
        if (tcbr->op != IR_CBR || fcbr->op != IR_CBR) continue;
        int hlab = hb->label;
        /* Each arm: one edge to header, other to same exit. */
        int t_to_h = ((int)tcbr->imm == hlab) || (tcbr->b == hlab);
        int f_to_h = ((int)fcbr->imm == hlab) || (fcbr->b == hlab);
        if (!t_to_h || !f_to_h) continue;
        int t_exit = ((int)tcbr->imm == hlab) ? tcbr->b : (int)tcbr->imm;
        int f_exit = ((int)fcbr->imm == hlab) ? fcbr->b : (int)fcbr->imm;
        if (t_exit < 0 || t_exit != f_exit) continue;

        /* Header bit-test: find BAND(iv, mask) feeding the CBR (direct or
         * via EQ/NE vs 0 / vs k). */
        IRValue cond = hcbr->a;
        if (cond < 0 || cond >= nv || udef[cond] < 0) continue;
        const IRInst *cd = &fn->insts.data[udef[cond]];
        IRValue band_v = -1;
        int64_t kbit = 0; /* required (iv&mask)==kbit for TRUE edge */
        if (cd->op == IR_BAND) {
            band_v = cond;
            /* CBR of BAND: true when nonzero → (iv&mask) != 0 */
            kbit = 0;
        } else if ((cd->op == IR_EQ || cd->op == IR_NE) && def_cnt[cond] == 1) {
            IRValue a = cd->a, b = cd->b;
            int64_t imm = 0;
            IRValue other = -1;
            if (b >= 0 && b < nv && is_const[b]) { imm = cval[b]; other = a; }
            else if (a >= 0 && a < nv && is_const[a]) { imm = cval[a]; other = b; }
            else continue;
            if (other < 0 || other >= nv || udef[other] < 0) continue;
            const IRInst *bd = &fn->insts.data[udef[other]];
            if (bd->op != IR_BAND || def_cnt[other] != 1) continue;
            band_v = other;
            if (cd->op == IR_EQ) {
                    kbit = imm;
            } else {
                /* NE: true when (iv&mask) != imm.  For imm==0, true means
                 * nonzero.  We only handle imm==0 for NE. */
                if (imm != 0) continue;
                    kbit = 0;
            }
        } else
            continue;

        const IRInst *band = &fn->insts.data[udef[band_v]];
        int64_t mask = 0;
        IRValue iv = -1;
        if (band->b >= 0 && band->b < nv && is_const[band->b]) {
            mask = cval[band->b]; iv = band->a;
        } else if (band->a >= 0 && band->a < nv && is_const[band->a]) {
            mask = cval[band->a]; iv = band->b;
        } else
            continue;
        if (mask <= 0 || mask > 0xffffffffLL || iv < 0 || iv >= nv) continue;
        /* Peel COPY to the phi IV. */
        {
            int peel = 0;
            while (iv >= 0 && iv < nv && peel++ < 4 && udef[iv] >= 0
                   && def_cnt[iv] == 1) {
                const IRInst *d = &fn->insts.data[udef[iv]];
                if (d->op != IR_COPY) break;
                iv = d->a;
            }
        }
        if (iv < 0 || iv >= nv || def_cnt[iv] < 2) continue;

        /* Find step from IV update in either arm (ADD iv, const). */
        int64_t step = -1;
        for (int ai = 0; ai < 2 && step < 0; ai++) {
            const CFGBlock *ab = ai ? fb : tb;
            for (size_t j = ab->start; j < ab->end; j++) {
                const IRInst *in = &fn->insts.data[j];
                if (in->op != IR_ADD || in->is_float) continue;
                int64_t s = 0;
                if (in->a == iv && in->b >= 0 && in->b < nv && is_const[in->b])
                    s = cval[in->b];
                else if (in->b == iv && in->a >= 0 && in->a < nv && is_const[in->a])
                    s = cval[in->a];
                else
                    continue;
                if (s > 0 && s <= 65536) { step = s; break; }
            }
        }
        if (step < 1) continue;

        /* Bound from arm latch: EQ/NE/LT of iv vs const (post-LFTR often NE).
         * The compare uses the post-increment value; find ADD result then CMP. */
        int64_t bound = -1;
        for (int ai = 0; ai < 2 && bound < 0; ai++) {
            const IRInst *acbr = ai ? fcbr : tcbr;
            /* Walk back from CBR cond to NE/EQ/LT vs const. */
            IRValue cv = acbr->a;
            if (cv < 0 || cv >= nv || udef[cv] < 0) continue;
            const IRInst *cmp = &fn->insts.data[udef[cv]];
            if (cmp->op != IR_NE && cmp->op != IR_EQ && cmp->op != IR_LT
                && cmp->op != IR_GE && cmp->op != IR_LE && cmp->op != IR_GT)
                continue;
            IRValue lhs = cmp->a, rhs = cmp->b;
            int64_t imm = 0;
            if (rhs >= 0 && rhs < nv && is_const[rhs]) imm = cval[rhs];
            else if (lhs >= 0 && lhs < nv && is_const[lhs]) {
                imm = cval[lhs]; lhs = rhs;
            } else
                continue;
            /* lhs should be iv or ADD(iv, step) / COPY thereof. */
            IRValue cur = lhs;
            int peel = 0;
            while (cur >= 0 && cur < nv && peel++ < 6) {
                if (cur == iv) { bound = imm; break; }
                if (udef[cur] < 0) break;
                const IRInst *d = &fn->insts.data[udef[cur]];
                if (d->op == IR_COPY) { cur = d->a; continue; }
                if (d->op == IR_ADD) {
                    if (d->a == iv || d->b == iv) { bound = imm; break; }
                }
                break;
            }
        }
        if (bound < 0) continue;

        /* Init from a COPY/CONST into iv dominated outside the loop — take
         * any unique const store to iv that is not inside T/F/H. */
        int64_t init = -1;
        int init_ok = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            const IRInst *in = &fn->insts.data[j];
            if (in->dst != iv) continue;
            if (j >= hb->start && j < hb->end) continue;
            if (j >= tb->start && j < tb->end) continue;
            if (j >= fb->start && j < fb->end) continue;
            if (in->op == IR_CONST && !in->is_float) {
                init = in->imm; init_ok = 1;
            } else if (in->op == IR_COPY && in->a >= 0 && in->a < nv
                       && is_const[in->a]) {
                init = cval[in->a]; init_ok = 1;
            }
        }
        if (!init_ok || init < 0) continue;
        /* Exact-trip: (bound - init) divisible by step (NE/EQ latch style). */
        if (bound <= init) continue;
        if ((bound - init) % step != 0) continue;

        /* Exiting IV value before the latch compare is bound (for NE after
         * increment into bound) — the IV entering the header on the last
         * iteration is bound - step.  That iteration takes the arm where
         * (iv & mask) matches the header predicate. */
        int64_t last_iv = bound - step;
        if (last_iv < init) continue;
        int64_t last_bits = last_iv & mask;
        /* TRUE edge of header goes to tlab.  Determine which arm runs when
         * (iv&mask)==kbit vs !=. */
        /* For BAND direct CBR: true when nonzero → last_bits != 0 takes T.
         * For EQ: true when == kbit.
         * For NE vs 0: true when != 0. */
        int last_takes_true;
        if (cd->op == IR_BAND)
            last_takes_true = (last_bits != 0);
        else if (cd->op == IR_EQ)
            last_takes_true = (last_bits == kbit);
        else /* NE vs 0 */
            last_takes_true = (last_bits != 0);

        int exit_arm = last_takes_true ? ti : fi; /* arm that can hit bound */
        int other_arm = last_takes_true ? fi : ti;
        /* Elide: other_arm's CBR → BR header. */
        IRInst *ocbr = &fn->insts.data[cfg.blocks[other_arm].end - 1];
        if (ocbr->op != IR_CBR) continue;
        ocbr->op = IR_BR;
        ocbr->a = -1;
        ocbr->b = -1;
        ocbr->imm = hlab;
        changed = 1;
        (void)exit_arm;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}

/* Physical layout for a latch-duplicated diamond: move the non-fallthrough
 * arm above the header so the fallthrough arm exits into the join without a
 * cross-arm jmp (gcc -freorder-blocks shape).  Order becomes:
 *   …; br header; arm_jmp; header; arm_fall; exit
 * Only fires when both arms CBR back to the header vs the same exit, and the
 * linear order is header → fallthrough-arm → jmp-arm → exit. */
static int opt_layout_diamond_cross_jmp(IRFunction *fn) {
    if (fn_has_nonlocal_cf(fn) || fn->insts.len == 0) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    for (size_t hi = 0; hi < cfg.num && !changed; hi++) {
        const CFGBlock *hb = &cfg.blocks[hi];
        if (hb->end == 0 || hb->end <= hb->start) continue;
        const IRInst *hcbr = &fn->insts.data[hb->end - 1];
        if (hcbr->op != IR_CBR) continue;
        int tlab = (int)hcbr->imm, flab = hcbr->b;
        int ti = cfg_find_label(&cfg, tlab);
        int fi = cfg_find_label(&cfg, flab);
        if (ti < 0 || fi < 0 || ti == fi) continue;
        int fall_i = -1, jmp_i = -1;
        if ((size_t)ti < cfg.num && cfg.blocks[ti].start == hb->end)
            { fall_i = ti; jmp_i = fi; }
        else if ((size_t)fi < cfg.num && cfg.blocks[fi].start == hb->end)
            { fall_i = fi; jmp_i = ti; }
        else
            continue;
        if (fall_i < 0 || jmp_i < 0) continue;
        const CFGBlock *fb = &cfg.blocks[fall_i];
        const CFGBlock *jb = &cfg.blocks[jmp_i];
        if (jb->start != fb->end) continue;
        if (fb->end == 0 || jb->end == 0) continue;
        const IRInst *fcbr = &fn->insts.data[fb->end - 1];
        const IRInst *jcbr = &fn->insts.data[jb->end - 1];
        if (fcbr->op != IR_CBR || jcbr->op != IR_CBR) continue;
        int hlab = hb->label;
        if (hlab < 0) continue;
        int f_to_h = ((int)fcbr->imm == hlab) || (fcbr->b == hlab);
        int j_to_h = ((int)jcbr->imm == hlab) || (jcbr->b == hlab);
        if (!f_to_h || !j_to_h) continue;
        int f_exit = ((int)fcbr->imm == hlab) ? fcbr->b : (int)fcbr->imm;
        int j_exit = ((int)jcbr->imm == hlab) ? jcbr->b : (int)jcbr->imm;
        if (f_exit < 0 || f_exit != j_exit) continue;
        int ei = cfg_find_label(&cfg, f_exit);
        if (ei < 0) continue;
        if (cfg.blocks[ei].start != jb->end) continue;
        if (fn->insts.data[hb->start].op != IR_LABEL) continue;
        if (fn->insts.data[jb->start].op != IR_LABEL) continue;
        if (fn->insts.data[fb->start].op != IR_LABEL) continue;
        /* Both arms must be small (body+latch only) — avoids rewriting
         * complex CFG that previously broke stage1 SSA/labels. */
        if (fb->end - fb->start > 24 || jb->end - jb->start > 24) continue;

        IRInstArray out;
        out.cap = fn->insts.len + 4;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));
        for (size_t i = 0; i < hb->start; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        int need_br = 1;
        if (out.len > 0) {
            const IRInst *last = &out.data[out.len - 1];
            if (last->op == IR_BR && (int)last->imm == hlab)
                need_br = 0;
            else if (last->op == IR_CBR || last->op == IR_RETURN
                     || last->op == IR_BR_TABLE)
                need_br = 0;
        }
        if (need_br) {
            opt_push_inst(&out,
                opt_make_inst(IR_BR, -1, -1, -1, hlab, 0, 0, 0,
                              fn->insts.data[hb->start].loc));
        }
        for (size_t i = jb->start; i < jb->end; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        for (size_t i = hb->start; i < hb->end; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        for (size_t i = fb->start; i < fb->end; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        for (size_t i = cfg.blocks[ei].start; i < fn->insts.len; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        free(fn->insts.data);
        fn->insts = out;
        changed = 1;
    }
    cfg_free(&cfg);
    return changed;
}






/* Sink COPYs that sit in a CBR block (ahead of band/test) into the unique
 * successor arm that uses them.  Keeps the shared test path free of
 * arm-private setup (gcc sink: rare `mov`+xor stays in the rare arm;
 * common can then fold its COPY of the trip IV into `add`). */
static int opt_sink_cbr_block_copies(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0 || fn_has_nonlocal_cf(fn)) return 0;
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    int *inst_blk = xmalloc(fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_blk[i] = -1;
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        if (blk->end <= blk->start || blk->num_succs != 2) continue;
        IRInst *last = &fn->insts.data[blk->end - 1];
        if (last->op != IR_CBR) continue;
        int s0 = blk->succs[0], s1 = blk->succs[1];
        if (s0 < 0 || s1 < 0 || (size_t)s0 >= cfg.num || (size_t)s1 >= cfg.num)
            continue;
        if (s0 == (int)bi || s1 == (int)bi) continue;

        for (size_t i = blk->start; i + 1 < blk->end; i++) {
            IRInst *cp = &fn->insts.data[i];
            if (cp->op != IR_COPY) continue;
            IRValue d = cp->dst, s = cp->a;
            if (d < 0 || d >= nv || s < 0 || s >= nv || d == s) continue;
            /* Do not sink the condition materialization. */
            if (d == last->a || s == last->a) continue;
            if (def_cnt[d] != 1) continue; /* only single-def temps */

            int use0 = 0, use1 = 0, use_else = 0;
            for (size_t j = 0; j < fn->insts.len; j++) {
                if (j == i) continue;
                IRInst *u = &fn->insts.data[j];
                int hit = 0;
                if (u->op != IR_ADDR && u->a == d) hit = 1;
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == d) hit = 1;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == d)
                    hit = 1;
                if (u->op == IR_CALL || u->op == IR_ASM) {
                    if (u->op == IR_CALL && u->call_callee == d) hit = 1;
                    for (int k = 0; k < u->call_nargs; k++)
                        if (u->call_args[k] == d) hit = 1;
                }
                if (!hit) continue;
                int ub = inst_blk[j];
                if (ub == s0) use0++;
                else if (ub == s1) use1++;
                else use_else++;
            }
            if (use_else || (use0 && use1) || (!use0 && !use1)) continue;
            int dest_blk = use0 ? s0 : s1;
            /* Insert COPY at the start of dest arm (after LABEL). */
            size_t dest_at = cfg.blocks[dest_blk].start;
            if (dest_at < fn->insts.len
                && fn->insts.data[dest_at].op == IR_LABEL)
                dest_at++;
            IRInst saved = *cp;
            /* Remove from CBR block. */
            memmove(&fn->insts.data[i], &fn->insts.data[i + 1],
                    (fn->insts.len - i - 1) * sizeof(IRInst));
            fn->insts.len--;
            if (dest_at > i) dest_at--;
            /* Grow and insert. */
            if (fn->insts.len + 1 > fn->insts.cap) {
                size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
                while (ncap < fn->insts.len + 1) ncap *= 2;
                fn->insts.cap = ncap;
                fn->insts.data = xrealloc(fn->insts.data, ncap * sizeof(IRInst));
            }
            memmove(&fn->insts.data[dest_at + 1], &fn->insts.data[dest_at],
                    (fn->insts.len - dest_at) * sizeof(IRInst));
            fn->insts.data[dest_at] = saved;
            fn->insts.len++;
            changed = 1;
            break;
        }
    }
    free(inst_blk); free(def_cnt); free(udef);
    cfg_free(&cfg);
    return changed;
}

/* Fold phi-resolution COPYs on diamond arms: `t = COPY s` where t is
 * multi-def and s is single-def (header lea or arm-local).  Substitute t→s
 * into same-block ALU uses only (not CALL/parallel COPYs).  When s is
 * BAND/BOR/BXOR of a multi-def peer phi, skip — folding lets 2-addr coalesce
 * onto that peer (ifconv xor-into-b).  Sink's BXOR of a single-def copy still
 * folds.  Runs after band fallthrough; commute_dying_lhs re-runs after. */
static int opt_fold_arm_header_copies(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    char *kill_copy = xmalloc(fn->insts.len);
    memset(kill_copy, 0, fn->insts.len);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        for (size_t i = blk->start; i < blk->end; i++) {
            IRInst *cp = &fn->insts.data[i];
            if (cp->op != IR_COPY) continue;
            IRValue d = cp->dst, s = cp->a;
            if (d < 0 || d >= nv || s < 0 || s >= nv || d == s) continue;
            /* Phi COPY (multi-def d + single-def s) or sunk/IV COPY
             * (single-def d, or multi-def d with dominating IV source). */
            if (def_cnt[d] < 1 || def_cnt[s] < 1) continue;
            if (udef[s] == -1) continue;
            int sunk = (def_cnt[d] == 1);
            int phi_copy = (def_cnt[d] >= 2 && def_cnt[s] == 1 && udef[s] >= 0);
            int phi_iv = (def_cnt[d] >= 2 && udef[s] == -2);
            int iv_src = (udef[s] == -2);
            if (!sunk && !phi_copy && !phi_iv) continue;
            if (sunk && !iv_src && !(def_cnt[s] == 1 && udef[s] >= 0))
                continue;
            /* s must dominate the COPY. */
            if (udef[s] >= 0) {
                if ((size_t)udef[s] >= blk->start && (size_t)udef[s] < blk->end
                    && (size_t)udef[s] >= i)
                    continue;
            } else {
                int redef = 0;
                for (size_t j = blk->start; j < i; j++) {
                    if (fn->insts.data[j].dst == s) { redef = 1; break; }
                }
                if (redef) continue;
            }
            if (udef[s] >= 0) {
                IRInst *sd = &fn->insts.data[udef[s]];
                IROpcode sop = sd->op;
                if (sop == IR_BAND || sop == IR_BOR || sop == IR_BXOR) {
                    int peer_phi = 0;
                    if (sd->a >= 0 && sd->a < nv && def_cnt[sd->a] >= 2)
                        peer_phi = 1;
                    if (sd->b >= 0 && sd->b < nv && def_cnt[sd->b] >= 2)
                        peer_phi = 1;
                    if (peer_phi)
                        continue;
                }
            }
            int subbed = 0;
            for (size_t j = i + 1; j < blk->end; j++) {
                IRInst *u = &fn->insts.data[j];
                if (u->dst == d || u->dst == s) break;
                if (u->op == IR_COPY || u->op == IR_CALL || u->op == IR_CBR
                    || u->op == IR_BR || u->op == IR_RETURN || u->op == IR_ASM)
                    continue;
                if (u->op != IR_ADD && u->op != IR_SUB && u->op != IR_BXOR
                    && u->op != IR_BAND && u->op != IR_BOR && u->op != IR_MUL
                    && u->op != IR_SHL && u->op != IR_SHR)
                    continue;
                if (u->a == d) { u->a = s; subbed = 1; }
                if (u->b == d) { u->b = s; subbed = 1; }
            }
            if (!subbed) continue;
            changed = 1;
            /* Kill COPY when arm-local uses are gone AND every remaining use
             * of d sits in a block that defines d before that use (sibling
             * phi arm).  Join uses without a local def keep the COPY. */
            int local_use = 0;
            for (size_t j = i + 1; j < blk->end; j++) {
                IRInst *u = &fn->insts.data[j];
                if (u->a == d || (u->op != IR_CBR && u->op != IR_CALL
                                  && u->op != IR_ASM && u->b == d)) {
                    local_use = 1; break;
                }
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == d) {
                    local_use = 1; break;
                }
                if (u->op == IR_CALL || u->op == IR_ASM) {
                    if (u->op == IR_CALL && u->call_callee == d) {
                        local_use = 1; break;
                    }
                    for (int k = 0; k < u->call_nargs; k++)
                        if (u->call_args[k] == d) { local_use = 1; break; }
                    if (local_use) break;
                }
            }
            if (!local_use) {
                int unsafe = 0;
                for (size_t j = 0; j < fn->insts.len && !unsafe; j++) {
                    if (j == i) continue;
                    IRInst *u = &fn->insts.data[j];
                    int hit = 0;
                    if (u->op != IR_ADDR && u->a == d) hit = 1;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == d) hit = 1;
                    if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == d)
                        hit = 1;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        if (u->op == IR_CALL && u->call_callee == d) hit = 1;
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == d) hit = 1;
                    }
                    if (!hit) continue;
                    if (j >= blk->start && j < blk->end) continue;
                    /* Find block of use; require a def of d earlier in it. */
                    size_t ub_start = 0, ub_end = 0;
                    int found = 0;
                    for (size_t b = 0; b < cfg.num; b++) {
                        if (j >= cfg.blocks[b].start && j < cfg.blocks[b].end) {
                            ub_start = cfg.blocks[b].start;
                            ub_end = cfg.blocks[b].end;
                            found = 1;
                            break;
                        }
                    }
                    if (!found) { unsafe = 1; break; }
                    int has_def = 0;
                    for (size_t k = ub_start; k < j && k < ub_end; k++) {
                        if (fn->insts.data[k].dst == d) { has_def = 1; break; }
                    }
                    if (!has_def) unsafe = 1;
                }
                if (!unsafe)
                    kill_copy[i] = 1;
            }
        }
    }
    free(def_cnt); free(udef);
    cfg_free(&cfg);
    if (!changed) { free(kill_copy); return 0; }
    /* Also drop any remaining multi-def COPYs with no uses at all. */
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (kill_copy[i]) continue;
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_SELECT || in->op == IR_RETURN) && in->c >= 0
            && in->c < nv)
            use_cnt[in->c]++;
        if (in->op == IR_CALL || in->op == IR_ASM) {
            if (in->op == IR_CALL && in->call_callee >= 0
                && in->call_callee < nv)
                use_cnt[in->call_callee]++;
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue a = in->call_args[k];
                if (a >= 0 && a < nv) use_cnt[a]++;
            }
        }
    }
    size_t w = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (kill_copy[i]) continue;
        if (in->op == IR_COPY && in->dst >= 0 && in->dst < nv
            && use_cnt[in->dst] == 0)
            continue;
        if (w != i) fn->insts.data[w] = *in;
        w++;
    }
    if (w != fn->insts.len) fn->insts.len = w;
    free(kill_copy);
    free(use_cnt);
    return changed;
}




/* Rotate `t = ADD a, b; a = COPY b; b = COPY t` into
 * `tmp = COPY b; b = ADD a, tmp; a = COPY tmp` (gcc mem2reg Fibonacci).
 * Saves one copy by writing the sum into b in place.  Both a and b must be
 * multi-def phis; t single-def; all uses of t stay in-block. */
static int opt_coalesce_fibonacci_add(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        for (size_t i = blk->start; i < blk->end; i++) {
            IRInst *cp_b = &fn->insts.data[i];
            if (cp_b->op != IR_COPY) continue;
            IRValue b = cp_b->dst, t = cp_b->a;
            if (b < 0 || b >= nv || t < 0 || t >= nv || b == t) continue;
            if (def_cnt[b] < 2 || def_cnt[t] != 1 || udef[t] < 0) continue;
            size_t di = (size_t)udef[t];
            if (di < blk->start || di >= i) continue;
            IRInst *ad = &fn->insts.data[di];
            if (ad->op != IR_ADD || ad->is_float) continue;
            if (ad->a != b && ad->b != b) continue;
            IRValue a = (ad->a == b) ? ad->b : ad->a;
            if (a < 0 || a >= nv || a == b || def_cnt[a] < 2) continue;
            size_t ai = (size_t)-1;
            for (size_t j = di + 1; j < i; j++) {
                IRInst *c = &fn->insts.data[j];
                if (c->op == IR_COPY && c->dst == a && c->a == b) {
                    ai = j;
                    break;
                }
            }
            if (ai == (size_t)-1) continue;
            int clash = 0;
            for (size_t j = di + 1; j < i && !clash; j++) {
                if (j == ai) continue;
                IRValue dst = fn->insts.data[j].dst;
                if (dst == a || dst == b) clash = 1;
            }
            if (clash) continue;
            int bad = 0;
            for (size_t j = 0; j < fn->insts.len && !bad; j++) {
                if (j == i || j == di) continue;
                IRInst *u = &fn->insts.data[j];
                int hit = (u->a == t);
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == t)
                    hit = 1;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == t)
                    hit = 1;
                if (hit && (j < blk->start || j >= blk->end)) bad = 1;
            }
            if (bad) continue;

            int width = ad->width ? ad->width : 4;
            int uns = ad->is_unsigned;
            SourceLoc loc = ad->loc;
            IRValue tmp = fn->next_value_id++;
            opt_set_value_meta(fn, (int)tmp, width, uns, 0);
            IRInst sav = opt_make_inst(IR_COPY, tmp, b, -1, 0, width, uns, 0, loc);
            if (fn->insts.len + 1 > fn->insts.cap) {
                size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
                while (ncap < fn->insts.len + 1) ncap *= 2;
                fn->insts.cap = ncap;
                fn->insts.data = xrealloc(fn->insts.data, ncap * sizeof(IRInst));
            }
            memmove(&fn->insts.data[di + 1], &fn->insts.data[di],
                    (fn->insts.len - di) * sizeof(IRInst));
            fn->insts.data[di] = sav;
            fn->insts.len++;
            size_t adi = di + 1;
            size_t aii = ai + 1;
            size_t bii = i + 1;

            ad = &fn->insts.data[adi];
            if (ad->a == b) ad->a = tmp;
            else ad->b = tmp;
            if (ad->a != a && ad->b == a) {
                IRValue sw = ad->a; ad->a = ad->b; ad->b = sw;
            }
            ad->dst = b;

            for (size_t j = adi + 1; j < fn->insts.len; j++) {
                if (j == bii) continue;
                IRInst *u = &fn->insts.data[j];
                if (u->a == t) u->a = b;
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == t)
                    u->b = b;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == t)
                    u->c = b;
            }
            fn->insts.data[aii].a = tmp;
            /* Kill b = COPY t */
            {
                size_t w = 0;
                for (size_t j = 0; j < fn->insts.len; j++) {
                    if (j == bii) continue;
                    if (w != j) fn->insts.data[w] = fn->insts.data[j];
                    w++;
                }
                fn->insts.len = w;
            }
            changed = 1;
            break;
        }
    }
    free(def_cnt); free(udef); cfg_free(&cfg);
    return changed;
}

/* Coalesce phi update `d = COPY t` onto `t = ADD d, m` (peeling COPY).
 * Rewrites to `d = ADD d, m` and drops the COPY chain (ifconv odd:
 * `a = a + (i & 7)` without a trailing mov).  ADD dst must be single-def;
 * m must be single-def and non-const (skip mem2reg-style phi+phi adds).
 * Mid COPY names may be multi-def across sibling arms — walk nearest
 * in-block defs and only require add_dst uses to stay in-block. */
static int opt_coalesce_inplace_phi_add(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, NULL, is_const, cval);
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    char *kill = xmalloc(fn->insts.len);
    memset(kill, 0, fn->insts.len);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        for (size_t i = blk->start; i < blk->end; i++) {
            IRInst *cp = &fn->insts.data[i];
            if (cp->op != IR_COPY) continue;
            IRValue d = cp->dst, t0 = cp->a;
            if (d < 0 || d >= nv || t0 < 0 || t0 >= nv || d == t0) continue;
            if (def_cnt[d] < 2) continue;
            IRValue cur = t0;
            size_t di = (size_t)-1;
            IRInst *ad = NULL;
            int peel_ok = 0;
            size_t scan_before = i;
            for (int hop = 0; hop < 6; hop++) {
                if (cur < 0 || cur >= nv) break;
                size_t ui = (size_t)-1;
                for (size_t k = scan_before; k > blk->start; ) {
                    k--;
                    if (fn->insts.data[k].dst == cur) { ui = k; break; }
                }
                if (ui == (size_t)-1) break;
                IRInst *u = &fn->insts.data[ui];
                if (u->op == IR_COPY) {
                    cur = u->a;
                    scan_before = ui;
                    continue;
                }
                if (u->op == IR_ADD && !u->is_float
                    && (u->a == d || u->b == d)) {
                    if (def_cnt[u->dst] != 1) break;
                    di = ui;
                    ad = u;
                    peel_ok = 1;
                }
                break;
            }
            if (!peel_ok || !ad) continue;
            IRValue m = (ad->a == d) ? ad->b : ad->a;
            if (m < 0 || m >= nv || m == d) continue;
            if (is_const[m] || def_cnt[m] != 1) continue;
            /* m peels to BAND (ifconv odd: a += (i & K)). */
            {
                IRValue cur = m;
                int saw_band = 0;
                for (int hop = 0; hop < 6 && cur >= 0 && cur < nv; hop++) {
                    size_t ui = (size_t)-1;
                    for (size_t k = di + 1; k > blk->start; ) {
                        k--;
                        if (fn->insts.data[k].dst == cur) { ui = k; break; }
                    }
                    if (ui == (size_t)-1 && def_cnt[cur] == 1) {
                        for (size_t k = 0; k < fn->insts.len; k++)
                            if (fn->insts.data[k].dst == cur) { ui = k; break; }
                    }
                    if (ui == (size_t)-1) break;
                    IRInst *md = &fn->insts.data[ui];
                    if (md->op == IR_BAND && !md->is_float) {
                        saw_band = 1; break;
                    }
                    if (md->op == IR_COPY) { cur = md->a; continue; }
                    break;
                }
                if (!saw_band) continue;
            }
            IRValue add_dst = ad->dst;
            /* Single-def add_dst: every use must be in this block. */
            int bad = 0;
            for (size_t j = 0; j < fn->insts.len && !bad; j++) {
                if (j == i || j == di) continue;
                IRInst *u = &fn->insts.data[j];
                int hit = (u->a == add_dst);
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == add_dst)
                    hit = 1;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == add_dst)
                    hit = 1;
                if (hit && (j < blk->start || j >= blk->end)) bad = 1;
            }
            if (bad) continue;
            int clash = 0;
            for (size_t j = di + 1; j < i; j++)
                if (fn->insts.data[j].dst == d) { clash = 1; break; }
            if (clash) continue;
            for (size_t j = di + 1; j < blk->end; j++) {
                if (j == i) continue;
                IRInst *u = &fn->insts.data[j];
                if (u->a == add_dst || u->a == t0) u->a = d;
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && (u->b == add_dst || u->b == t0))
                    u->b = d;
                if ((u->op == IR_SELECT || u->op == IR_RETURN)
                    && (u->c == add_dst || u->c == t0))
                    u->c = d;
            }
            if (ad->a != d) {
                IRValue tmp = ad->a;
                ad->a = ad->b;
                ad->b = tmp;
            }
            ad->dst = d;
            kill[i] = 1;
            if (t0 != add_dst) {
                for (size_t k = i; k > blk->start; ) {
                    k--;
                    IRInst *u = &fn->insts.data[k];
                    if (u->dst != t0) continue;
                    if (u->op == IR_COPY) kill[k] = 1;
                    break;
                }
            }
            changed = 1;
            break;
        }
    }
    free(def_cnt); free(is_const); free(cval); cfg_free(&cfg);
    if (!changed) { free(kill); return 0; }
    size_t w = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (kill[i]) continue;
        if (w != i) fn->insts.data[w] = fn->insts.data[i];
        w++;
    }
    fn->insts.len = w;
    free(kill);
    return 1;
}

/* Coalesce `phi = COPY (phi ^ tmp)` into in-place `phi ^= tmp`.
 * After retarget_dying, the shape is often `t = MUL/BAND…; t = BXOR t, phi;
 * phi = COPY t`.  Rewriting the BXOR onto phi drops the trailing mov
 * (store_imm_ptr acc ^= words[i]*(i+1)).  Also handles a distinct xor
 * temp with sole use COPY into a multi-def phi. */
static int opt_coalesce_inplace_phi_bxor(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, NULL, NULL, NULL);
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    char *kill = xmalloc(fn->insts.len);
    memset(kill, 0, fn->insts.len);
    int changed = 0;
    for (size_t bi = 0; bi < cfg.num && !changed; bi++) {
        const CFGBlock *blk = &cfg.blocks[bi];
        for (size_t i = blk->start; i < blk->end; i++) {
            IRInst *cp = &fn->insts.data[i];
            if (cp->op != IR_COPY) continue;
            IRValue d = cp->dst, t = cp->a;
            if (d < 0 || d >= nv || t < 0 || t >= nv || d == t) continue;
            if (def_cnt[d] < 2) continue;
            /* Find BXOR defining t in this block (latest before COPY). */
            size_t xi = (size_t)-1;
            for (size_t k = i; k > blk->start; ) {
                k--;
                IRInst *u = &fn->insts.data[k];
                if (u->dst != t) continue;
                if (u->op == IR_BXOR && !u->is_float)
                    xi = k;
                break; /* first def of t walking back */
            }
            if (xi == (size_t)-1) continue;
            IRInst *xr = &fn->insts.data[xi];
            /* One operand must be the phi. */
            if (xr->a != d && xr->b != d) continue;
            /* External uses of t: allow BXOR reading t as the retargeted
             * dying operand (a or b == t && dst == t), and this COPY only. */
            int bad_use = 0;
            for (size_t j = 0; j < fn->insts.len && !bad_use; j++) {
                if (j == i || j == xi) continue;
                IRInst *u = &fn->insts.data[j];
                if (u->a == t) bad_use = 1;
                if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                    && u->b == t)
                    bad_use = 1;
                if ((u->op == IR_SELECT || u->op == IR_RETURN) && u->c == t)
                    bad_use = 1;
                if (u->op == IR_CALL || u->op == IR_ASM) {
                    for (int k = 0; k < u->call_nargs; k++)
                        if (u->call_args[k] == t) bad_use = 1;
                }
            }
            if (bad_use) continue;
            /* No redef of phi between xor and copy. */
            int clash = 0;
            for (size_t j = xi + 1; j < i; j++)
                if (fn->insts.data[j].dst == d) { clash = 1; break; }
            if (clash) continue;
            /* Retarget BXOR onto phi.  If a/b was the old xor temp (retarget
             * chain t = BXOR t, phi), leave that operand as t — the prior
             * MUL/BAND still defines t once BXOR no longer writes it. */
            xr->dst = d;
            kill[i] = 1;
            changed = 1;
            break;
        }
    }
    free(def_cnt); cfg_free(&cfg);
    if (!changed) { free(kill); return 0; }
    size_t w = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (kill[i]) continue;
        if (w != i) fn->insts.data[w] = fn->insts.data[i];
        w++;
    }
    fn->insts.len = w;
    free(kill);
    return 1;
}

/* When `d = XOR/ADD s, x` (or swapped) and s is a same-block single-def
 * BAND/etc used only here, retarget that def onto d so isel does
 * `mov d,i; and; xor` without a temp (gcc ifconv even arm). */
static int opt_retarget_dying_operand_def(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    int *use_cnt = xmalloc((size_t)nv * sizeof(int));
    memset(use_cnt, 0, (size_t)nv * sizeof(int));
    opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;
        if (in->a >= 0 && in->a < nv) use_cnt[in->a]++;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            use_cnt[in->b]++;
        if ((in->op == IR_SELECT || in->op == IR_RETURN) && in->c >= 0
            && in->c < nv)
            use_cnt[in->c]++;
    }
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        /* Only BXOR: ifconv even arm `a = xor m, b` with m = and.
         * ADD `a = add a, m` must keep m separate so isel does
         * `add a, m` (gcc odd arm), not and+add into a temp then mov. */
        if (in->op != IR_BXOR)
            continue;
        IRValue d = in->dst;
        if (d < 0 || d >= nv) continue;
        if (in->a == d || in->b == d) continue;
        for (int side = 0; side < 2; side++) {
            IRValue s = side ? in->b : in->a;
            if (s < 0 || s >= nv || s == d) continue;
            if (def_cnt[s] != 1 || udef[s] < 0 || use_cnt[s] != 1) continue;
            size_t di = (size_t)udef[s];
            if (di >= i) continue;
            IRInst *sd = &fn->insts.data[di];
            if (sd->op != IR_BAND && sd->op != IR_BOR && sd->op != IR_ADD
                && sd->op != IR_SUB && sd->op != IR_SHL && sd->op != IR_SHR
                && sd->op != IR_MUL)
                continue;
            int clash = 0;
            for (size_t j = di + 1; j < i; j++) {
                IRInst *u = &fn->insts.data[j];
                if (u->dst == d) { clash = 1; break; }
                if (u->a == d || (u->op != IR_CBR && u->op != IR_CALL
                                  && u->op != IR_ASM && u->b == d)) {
                    clash = 1; break;
                }
            }
            if (clash) continue;
            /* Retarget: sd defines d; in reads d on this side. */
            sd->dst = d;
            if (side) in->b = d;
            else in->a = d;
            changed = 1;
            /* Refresh use/def for safety on next candidates — one per call. */
            free(def_cnt); free(udef); free(use_cnt);
            return 1;
        }
    }
    free(def_cnt); free(udef); free(use_cnt);
    return changed;
}

/* Prefer fallthrough after CBR(BAND(x,m)) the way gcc -O1 lays out
 * latch-duplicated diamonds. Shape: [pre][header][post][exit].
 * Rare masks (no calls): nonzero/common falls through (`test $m; je rare`).
 * Parity (m==1, no calls): bit-test-only headers want odd fallthrough
 * (`test $1; je even`); header with shared secondary wants even fallthrough.
 * When BOTH arms contain a CALL (shrink_wrap / reorder_blocks), gcc puts
 * the nonzero/true arm above with `jne` and the zero arm as fallthrough
 * (`test; jne common` / `test $1; jne odd`), latch on the taken arm.
 * Swap arms when fallthrough polarity mismatches that preference.
 */
static int opt_layout_band_fallthrough(IRFunction *fn) {
    if (fn_has_nonlocal_cf(fn) || fn->insts.len == 0) return 0;
    int nv = fn->next_value_id;
    if (nv <= 0) return 0;

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    int *def_cnt = xmalloc((size_t)nv * sizeof(int));
    int *udef = xmalloc((size_t)nv * sizeof(int));
    char *is_const = xmalloc((size_t)nv);
    int64_t *cval = xmalloc((size_t)nv * sizeof(int64_t));
    opt_build_def_counts(fn, def_cnt, udef, is_const, cval);

    int changed = 0;
    for (size_t hi = 0; hi < cfg.num && !changed; hi++) {
        const CFGBlock *hb = &cfg.blocks[hi];
        if (hb->end == 0 || hb->end <= hb->start) continue;
        if (fn->insts.data[hb->start].op != IR_LABEL) continue;
        IRInst *hcbr = &fn->insts.data[hb->end - 1];
        if (hcbr->op != IR_CBR) continue;
        if (hcbr->a < 0 || hcbr->a >= nv || udef[hcbr->a] < 0) continue;

        IRValue cond = hcbr->a;
        const IRInst *band = NULL;
        for (int hop = 0; hop < 4 && cond >= 0 && cond < nv && udef[cond] >= 0;
             hop++) {
            const IRInst *d = &fn->insts.data[udef[cond]];
            if (d->op == IR_COPY || d->op == IR_ZEXT || d->op == IR_SEXT
                || d->op == IR_TRUNC) {
                cond = d->a;
                continue;
            }
            if (d->op == IR_BAND) band = d;
            break;
        }
        if (!band) continue;
        int64_t mval = -1;
        if (band->a >= 0 && band->a < nv && is_const[band->a])
            mval = cval[band->a];
        else if (band->b >= 0 && band->b < nv && is_const[band->b])
            mval = cval[band->b];
        if (mval <= 0) continue;
        uint64_t m = (uint64_t)mval;
        if ((m & (m + 1)) != 0) continue;

        int tlab = (int)hcbr->imm, flab = hcbr->b;
        int ti = cfg_find_label(&cfg, tlab);
        int fi = cfg_find_label(&cfg, flab);
        if (ti < 0 || fi < 0 || ti == fi) continue;

        int post_i = -1;
        if ((size_t)ti < cfg.num && cfg.blocks[ti].start == hb->end)
            post_i = ti;
        else if ((size_t)fi < cfg.num && cfg.blocks[fi].start == hb->end)
            post_i = fi;
        else
            continue;
        int pre_i = (post_i == ti) ? fi : ti;
        if (pre_i < 0) continue;
        const CFGBlock *pre = &cfg.blocks[pre_i];
        const CFGBlock *post = &cfg.blocks[post_i];
        if (pre->end == 0 || post->end == 0) continue;
        if (pre->end != hb->start) continue;
        if (fn->insts.data[pre->start].op != IR_LABEL) continue;
        if (fn->insts.data[post->start].op != IR_LABEL) continue;
        if (pre->end - pre->start > 24 || post->end - post->start > 24)
            continue;

        const IRInst *post_last = &fn->insts.data[post->end - 1];
        const IRInst *pre_last = &fn->insts.data[pre->end - 1];
        int shape = 0; /* 1 = post BR header; 2 = post latch CBR */
        int exit_lab = -1;
        if (post_last->op == IR_BR && (int)post_last->imm == hb->label) {
            shape = 1;
            if (pre_last->op == IR_CBR) {
                int pt = (int)pre_last->imm, pf = pre_last->b;
                if (pt == hb->label) exit_lab = pf;
                else if (pf == hb->label) exit_lab = pt;
                else continue;
            }
        } else if (post_last->op == IR_CBR) {
            int pt = (int)post_last->imm, pf = post_last->b;
            if (pt == hb->label) exit_lab = pf;
            else if (pf == hb->label) exit_lab = pt;
            else continue;
            /* pre must fall into header (no BR/CBR away). */
            if (pre_last->op == IR_BR || pre_last->op == IR_CBR
                || pre_last->op == IR_RETURN || pre_last->op == IR_BR_TABLE)
                continue;
            shape = 2;
        } else {
            continue;
        }

        int ei = -1;
        if (exit_lab >= 0) {
            ei = cfg_find_label(&cfg, exit_lab);
            if (ei < 0) continue;
            if (shape == 1 && cfg.blocks[ei].start != post->end) continue;
            if (shape == 2 && cfg.blocks[ei].start != post->end) continue;
        } else if (post->end >= fn->insts.len) {
            continue;
        }

        /* Header extras beyond the bit-test (e.g. MUL/ADD for shared lea)
         * decide parity polarity; rare masks want nonzero fallthrough unless
         * both arms call (then gcc keeps nonzero as the taken/above arm). */
        int header_has_extra = 0;
        for (size_t hx = hb->start; hx < hb->end; hx++) {
            const IRInst *x = &fn->insts.data[hx];
            if (x->op == IR_LABEL || x->op == IR_CBR || x->op == IR_DBG_VALUE)
                continue;
            if (x->op == IR_CONST || x->op == IR_COPY || x->op == IR_ZEXT
                || x->op == IR_SEXT || x->op == IR_TRUNC)
                continue;
            if (x == band || (band->dst >= 0 && x->dst == band->dst))
                continue;
            header_has_extra = 1;
            break;
        }
        int pre_has_call = 0, post_has_call = 0;
        for (size_t hx = pre->start; hx < pre->end; hx++)
            if (fn->insts.data[hx].op == IR_CALL) { pre_has_call = 1; break; }
        for (size_t hx = post->start; hx < post->end; hx++)
            if (fn->insts.data[hx].op == IR_CALL) { post_has_call = 1; break; }
        int both_call = pre_has_call && post_has_call;
        int want_true_fall = both_call ? 0 : ((m > 1) || !header_has_extra);
        int true_is_fall = (post_i == ti);
        if (want_true_fall == true_is_fall) continue;
        IRInstArray out;
        out.cap = fn->insts.len + 4;
        out.len = 0;
        out.data = xmalloc(out.cap * sizeof(IRInst));
        for (size_t i = 0; i < pre->start; i++)
            opt_push_inst(&out, fn->insts.data[i]);

        if (shape == 1) {
            /* post without final BR header — falls into header. */
            for (size_t i = post->start; i + 1 < post->end; i++)
                opt_push_inst(&out, fn->insts.data[i]);
        } else {
            /* post with latch CBR — keep as-is; placed before header so
             * continue-to-header becomes fallthrough after invert. */
            for (size_t i = post->start; i < post->end; i++)
                opt_push_inst(&out, fn->insts.data[i]);
        }

        for (size_t i = hb->start; i < hb->end; i++)
            opt_push_inst(&out, fn->insts.data[i]);

        if (shape == 1) {
            /* pre keeps latch CBR (targets unchanged by label). */
            for (size_t i = pre->start; i < pre->end; i++)
                opt_push_inst(&out, fn->insts.data[i]);
            if (pre_last->op != IR_CBR) {
                opt_push_inst(&out,
                    opt_make_inst(IR_BR, -1, -1, -1, hb->label, 0, 0, 0,
                                  pre_last->loc));
            }
        } else {
            /* pre previously fell into header — now needs BR header. */
            for (size_t i = pre->start; i < pre->end; i++)
                opt_push_inst(&out, fn->insts.data[i]);
            opt_push_inst(&out,
                opt_make_inst(IR_BR, -1, -1, -1, hb->label, 0, 0, 0,
                              pre_last->loc));
        }

        size_t tail = (ei >= 0) ? cfg.blocks[ei].start : post->end;
        for (size_t i = tail; i < fn->insts.len; i++)
            opt_push_inst(&out, fn->insts.data[i]);
        free(fn->insts.data);
        fn->insts = out;
        changed = 1;
    }
    free(def_cnt); free(udef); free(is_const); free(cval);
    cfg_free(&cfg);
    return changed;
}

static int opt_reorder_blocks(IRFunction *fn) {
    int changed = 0;
    for (size_t i = 0; i + 1 < fn->insts.len; i++) {
        IRInst *cbr = &fn->insts.data[i];
        if (cbr->op != IR_CBR) continue;
        /* Fallthrough must be the very next insn: only DBG_VALUE may intervene.
         * Skipping arbitrary ops (old code) made intervening side effects run
         * on the wrong edge and broke stage2. */
        size_t j = i + 1;
        while (j < fn->insts.len && fn->insts.data[j].op == IR_DBG_VALUE)
            j++;
        if (j >= fn->insts.len || fn->insts.data[j].op != IR_LABEL) continue;
        int next_lbl = (int)fn->insts.data[j].imm;
        if (next_lbl != (int)cbr->imm) continue; /* next is not true target */
        if (cbr->b == next_lbl) continue;
        /* Invert: swap true/false, invert condition value via EQ<->NE etc.
         * Prefer inserting XOR or flipping compare opcode of unique def. */
        int nv = fn->next_value_id;
        if (cbr->a < 0 || cbr->a >= nv) continue;
        /* Locate unique compare. */
        int *udef = xmalloc((size_t)nv * sizeof(int));
        int *def_cnt = xmalloc((size_t)nv * sizeof(int));
        opt_build_def_counts(fn, def_cnt, udef, NULL, NULL);
        if (udef[cbr->a] >= 0 && def_cnt[cbr->a] == 1) {
            IRInst *cmp = &fn->insts.data[udef[cbr->a]];
            IROpcode nop = cmp->op;
            /* Only EQ/NE: relational invert interacts badly with
             * unsigned/signed and loop latches during bootstrap. */
            switch (cmp->op) {
            case IR_EQ: nop = IR_NE; break;
            case IR_NE: nop = IR_EQ; break;
            default: nop = cmp->op; break;
            }
            if (nop != cmp->op) {
                /* Only invert if compare has a single use (this CBR). */
                int uses = 0;
                for (size_t u = 0; u < fn->insts.len; u++) {
                    IRInst *x = &fn->insts.data[u];
                    if (x->a == cbr->a || (x->op != IR_CBR && x->b == cbr->a)
                        || x->c == cbr->a)
                        uses++;
                }
                if (uses == 1) {
                    cmp->op = nop;
                    int t = (int)cbr->imm;
                    cbr->imm = cbr->b;
                    cbr->b = t;
                    changed = 1;
                }
            }
        }
        free(udef); free(def_cnt);
        if (changed) break;
    }
    return changed;
}


void opt(IRModule *ir, int opt_level, int want_debug) {
    g_opt_o2_mode = opt_level >= 2;
    ra_set_o1_mode(opt_level > 0);
    ra_set_o2_mode(g_opt_o2_mode);
    codegen_set_o1_mode(opt_level > 0);

    if (opt_level == 0) {
        for (size_t i = 0; i < ir->functions.len; i++) {
            IRFunction *fn = &ir->functions.data[i];
            ra_set_reserve_va_scratch(0);
            pin_scalar_allocas(fn);
            scalar_cleanup(fn);
            if (want_debug) {
                ExtractedMarker *markers = NULL;
                int nmarkers = 0;
                extract_markers(fn, &markers, &nmarkers);
                fn->ra = reg_alloc(fn);
                fn->ra_xmm = reg_alloc_xmm(fn);
                if (nmarkers > 0) reinsert_markers(fn, markers, nmarkers);
                free(markers);
            } else {
                fn->ra = reg_alloc(fn);
                fn->ra_xmm = reg_alloc_xmm(fn);
            }
        }
        ra_set_o1_mode(0);
        return;
    }

    /* -O1 Phase 1: per-function mem2reg + SROA + scalar cleanup. */
    for (size_t i = 0; i < ir->functions.len; i++) {
        IRFunction *fn = &ir->functions.data[i];
        opt_unpin_cgoto_scalars(fn);
        opt_lower_scalar_va(fn);
        opt_mem2reg(fn, want_debug);
        scalar_opt_o1(fn);
        if (opt_sroa(fn)) {
            opt_mem2reg(fn, want_debug);
            scalar_opt_o1(fn);
        }
    }

    /* -O1 Phase 2: module-level static function inlining. */
    opt_inline_module(ir);

    /* Module-level DSE of stores to never-loaded `static` objects
     * (in-loop only).  Must run before Phase 2b vectorization/load
     * forwarding: afterwards a live load may no longer appear as a
     * LOAD_PTR of the GADDR (vectorized away, forwarded to SSA), the
     * escape check passes vacuously, and live in-loop stores get
     * deleted (narrow -O2 read stale words[] values). */
    if (opt_dse_unloaded_static(ir)) {
        for (size_t i = 0; i < ir->functions.len; i++)
            scalar_opt_o1(&ir->functions.data[i]);
    }

    /* -O1 Phase 2b: per-function packed 64-bit split + GEP distribution + local
     * load/store forwarding + loop scalar global promotion + GVN/CSE + LICM. */
    for (size_t i = 0; i < ir->functions.len; i++) {
        IRFunction *fn = &ir->functions.data[i];
        int has_loop = fn_has_potential_loop(fn);
        int ch = 0;
        /* gcc -fmalloc-dce: non-escaping malloc/free pairs on the stack. */
        if (opt_malloc_dce(fn)) {
            opt_sroa(fn);
            opt_mem2reg(fn, want_debug);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (opt_split_packed_i64(fn)) {
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (has_loop) {
            /* Enough rounds to lift several loop-carried scalars (e.g. tls
             * promotes three TLS globals).  Each call only lifts one candidate,
             * so -O1 needs the same budget as -O2 here; stopping early is fine
             * when a round finds nothing. */
            int promote_rounds = 8;
            for (int pr = 0; pr < promote_rounds; pr++) {
                if (!opt_loop_scalar_promote(ir, fn)) break;
                opt_mem2reg(fn, want_debug);
                scalar_opt_o1(fn);
                ch = 1;
            }
        }
        if (opt_dist_gep(fn)) {
            opt_reassoc_add(fn);
            opt_gvn(fn);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (opt_local_mem(ir, fn)) { scalar_opt_o1(fn); ch = 1; }
        if (opt_bypass_agg_copy(ir, fn, want_debug)) { scalar_opt_o1(fn); ch = 1; }
        if (opt_forward_agg_call_ret(ir, fn, want_debug)) { scalar_opt_o1(fn); ch = 1; }
        if (opt_gvn(fn))           { scalar_opt_o1(fn); ch = 1; }
        if (opt_devirt_static_fp(ir, fn)) {
            opt_gvn(fn);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (has_loop && opt_licm_pure_call(ir, fn)) {
            opt_gvn(fn);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (has_loop && opt_licm(ir, fn)) {
            opt_gvn(fn);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (has_loop && opt_dist_gep(fn)) {
            opt_reassoc_add(fn);
            opt_gvn(fn);
            scalar_opt_o1(fn);
            opt_licm_pure_call(ir, fn);
            opt_licm(ir, fn);
            opt_gvn(fn);
            scalar_opt_o1(fn);
            ch = 1;
        }
        if (ch && opt_local_mem(ir, fn))
            scalar_opt_o1(fn);
        /* Run up to 2 IV strength-reduction passes (e.g. align has 2 arrays),
         * then rotate loops to bottom-tested form for 1 branch/iteration. */
        /* One loop per call.  A function can have several multiplied IVs
         * (init loops plus the hot loop); keep going until they are gone. */
        if (has_loop) {
            int sr_did = 0;
            for (int sr = 0; sr < 12 && opt_iv_sr(fn); sr++) {
                scalar_opt_o1(fn);
                sr_did = 1;
            }
            if (sr_did) {
                opt_gvn(fn);
                scalar_opt_o1(fn);
            }
        }
        if (has_loop && opt_loop_rotate(fn)) {
            scalar_opt_o1(fn);
        }
        if (has_loop && opt_skip_known_trip(fn)) {
            scalar_opt_o1(fn);
        }
        if (has_loop && opt_nonneg_iv_divmod(fn)) {
            scalar_opt_o1(fn);
        }
        if (opt_reassoc_add(fn)) {
            scalar_opt_o1(fn);
        }
        /* gcc -O1 -ftree-slsr: collapse same-base multiples in additive
         * trees to a single multiply (before SCEV/IV passes see the tree). */
        if (opt_slsr(fn)) {
            scalar_opt_o1(fn);
        }
        /* SCEV before unroll while the IV step is still +1. */
        if (has_loop && opt_scev_cprop(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_scev_exit_store(fn))
            scalar_opt_o1(fn);
        if (g_opt_o2_mode && has_loop && opt_loop_vectorize_narrow(fn)) {
            /* The narrow kernel is already a complete target operation.
             * Do not let later scalar cleanup/unrolling treat it as an
             * unknown pure instruction and delete or duplicate it. */
            continue;
        }
        if (g_opt_o2_mode && has_loop && opt_loop_vectorize4(fn)) {
            opt_mem2reg(fn, want_debug);
            scalar_opt_o1(fn);
            opt_local_mem(ir, fn);
            opt_gvn(fn);
            scalar_opt_o1(fn);
        }
        if (g_opt_o2_mode && has_loop && opt_loop_unroll2(fn)) {
            /* gcc enables -funroll-loops at -O2, not -O1. */
            /* Fold `(i + 1) + 1 -> i + 2` BEFORE opt_dist_gep so 4x-unrolled
             * iterations 2 and 3 distribute to `base + i*scale + 2*scale` and
             * `base + i*scale + 3*scale`. */
            scalar_opt_o1(fn);
            if (opt_dist_gep(fn))
                scalar_opt_o1(fn);
            opt_local_mem(ir, fn);
            opt_gvn(fn);
            if (opt_fre_div(fn))
                scalar_opt_o1(fn);
            scalar_opt_o1(fn);
        }
        /* Tiny constant trips (1..4), including early-exit byte compares,
         * are fully unrolled only at -O2.  Readonly literal bytes then fold
         * to immediates so the compare is `cmp $imm` rather than a counted
         * movsx loop. */
        if (g_opt_o2_mode && has_loop && opt_loop_full_unroll(fn)) {
            scalar_opt_o1(fn);
            if (opt_dist_gep(fn))
                scalar_opt_o1(fn);
            /* The unrolled byte-compare chain reloads the same fields at
             * each join.  Forward those loads now that the blocks exist. */
            opt_local_mem(ir, fn);
        }
        if (opt_fold_imm_static_load(ir, fn))
            scalar_opt_o1(fn);
        if (g_opt_o2_mode && opt_fold_ro_load(ir, fn))
            scalar_opt_o1(fn);
        /* strlen-shaped scans become a call to the word-at-a-time runtime
         * strlen.  Run before if-conversion so the zero test is still a branch. */
        if (g_opt_o2_mode && has_loop && opt_strlen_idiom(fn))
            scalar_opt_o1(fn);
        if (g_opt_o2_mode) {
            for (int pk = 0; pk < 16 && opt_pack_byte_cmps(fn); pk++)
                scalar_opt_o1(fn);
            if (opt_skip_same_size(fn))
                scalar_opt_o1(fn);
        }
        if (g_opt_o2_mode && opt_correlate_switch(fn))
            scalar_opt_o1(fn);
        if (opt_compare_elim(fn))
            scalar_opt_o1(fn);
        /* phiopt before if-conversion (gcc tree-ssa-phiopt before RTL ifcvt). */
        for (int po = 0; po < 4 && opt_phiopt(fn); po++)
            scalar_opt_o1(fn);
        /* Prove (x&K)==0 from IV range before if-conversion eats the CBR.
         * mask_ifconv first so K|M combine happens while the diamond exists. */
        if (opt_bit_disjoint_add(fn))
            scalar_opt_o1(fn);
        if (opt_bit_mask_ifconv(fn))
            scalar_opt_o1(fn);
        if (opt_bit_cbr_range(fn))
            scalar_opt_o1(fn);
        int ncbr = fn_count_cbr(fn);
        if (ncbr >= 1 && opt_if_convert(fn, 0))
            scalar_opt_o1(fn);
        if (opt_select_abs(fn))
            scalar_opt_o1(fn);
        if (opt_select_xor1(fn))
            scalar_opt_o1(fn);
        if (ncbr >= 2 && opt_jump_thread(fn))
            scalar_opt_o1(fn);
        if (ncbr >= 1 && opt_if_convert(fn, 1))
            scalar_opt_o1(fn);
        if (opt_select_abs(fn))
            scalar_opt_o1(fn);
        if (opt_select_xor1(fn))
            scalar_opt_o1(fn);
        /* gcc -O1 tree-ccp / forwprop / sink / phiopt / move-loop-stores */
        if (opt_bit_disjoint_add(fn))
            scalar_opt_o1(fn);
        for (int ccp = 0; ccp < 4 && opt_ccp(fn); ccp++)
            scalar_opt_o1(fn);
        if (opt_forwprop(fn))
            scalar_opt_o1(fn);
        if (opt_combine_acc_adds(fn))
            scalar_opt_o1(fn);
        if (opt_form_xor_ab_sum(fn))
            scalar_opt_o1(fn);
        /* CCP may fold an arm to a single ADD/const (e.g. x==K → x*3+1
         * becomes +52).  Re-run diamond if-conversion so the cheaper form
         * fits the -O1 real_ops budget and becomes IR_SELECT / cmov. */
        if (fn_count_cbr(fn) >= 1 && opt_if_convert(fn, 1))
            scalar_opt_o1(fn);
        if (opt_select_xor1(fn))
            scalar_opt_o1(fn);
        if (opt_bit_disjoint_add(fn))
            scalar_opt_o1(fn);
        for (int bccp = 0; bccp < 4 && opt_bit_ccp(fn); bccp++)
            scalar_opt_o1(fn);
        /* gcc -fbit-tests: BAND(x, 1<<k) boolean -> shr + test $1. */
        if (opt_bit_test_var(fn))
            scalar_opt_o1(fn);
        if (opt_bit_cbr_range(fn))
            scalar_opt_o1(fn);
        if (opt_bit_mask_ifconv(fn))
            scalar_opt_o1(fn);
        if (opt_ivcanon(fn))
            scalar_opt_o1(fn);
        /* gcc -O1 keeps the trip IV at 0..N and folds `acc + (i+C)` into
         * `lea C(%acc,%i,1)`.  Skip IV bias that rewrites init/bound by +C. */
        for (int ivp = 0; ivp < 6 && has_loop && opt_ivopts(fn); ivp++)
            scalar_opt_o1(fn);
        if (has_loop && opt_iv_bias_mul_add_const(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_iv_bias(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_lftr(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_iv_absorb_offset(fn))
            scalar_opt_o1(fn);
        if (has_loop) {
            for (int pi = 0; pi < 4 && opt_iv_to_pointer(fn); pi++)
                scalar_opt_o1(fn);
        }
        /* Promote secondary IV to the trip test before countdown rewrites
         * the step-1 primary into sub/jne (allocation_dce/gvn gcc shape). */
        if (has_loop && opt_lftr_to_secondary(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_iv_peel_init_to_lea(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_empty_loop_countdown(fn))
            scalar_opt_o1(fn);
        /* Multiple loops in one function each need a turn: a prior sibling
         * may still carry a real index trip test that LFTR rewrites first. */
        for (int lp = 0; lp < 4 && has_loop && opt_lftr_to_pointer(fn); lp++) {
            scalar_opt_o1(fn);
            if (opt_skip_known_trip(fn))
                scalar_opt_o1(fn);
        }
        if (has_loop && opt_end_add_use_ptr_iv(fn))
            scalar_opt_o1(fn);
        if (opt_combine_acc_adds(fn))
            scalar_opt_o1(fn);
        if (opt_form_xor_ab_sum(fn))
            scalar_opt_o1(fn);
        /* Expand each lea-friendly secondary (i*3 and i*5) to path MUL/lea. */
        for (int ex = 0; ex < 4 && has_loop && opt_iv_expand_lea_sr(fn); ex++)
            scalar_opt_o1(fn);
        /* No late skip_known_trip re-run here: after unrolling/LFTR the
         * EQ/NE guard proof can fire on a remainder-loop header whose
         * stepped-IV scan only sees the local block (opt_fre -O2 lost
         * remainder iterations).  The early call sites fold the same
         * guards before IV shaping, where the proof is valid. */
        if (opt_commute_dying_lhs(fn))
            scalar_opt_o1(fn);
        for (int sa = 0; sa < 4 && opt_sink_add_imm_after_base(fn); sa++)
            scalar_opt_o1(fn);
        if (opt_compare_elim(fn))
            scalar_opt_o1(fn);
        for (int sk = 0; sk < 4 && opt_sink(fn); sk++)
            scalar_opt_o1(fn);
        for (int po = 0; po < 4 && opt_phiopt(fn); po++)
            scalar_opt_o1(fn);
        if (opt_phiprop(fn))
            scalar_opt_o1(fn);
        if (opt_cbr_same_target(fn))
            scalar_opt_o1(fn);
        if (opt_fre_div(fn))
            scalar_opt_o1(fn);
        /* gcc -O1 -ftree-builtin-call-dce: duplicate pure bit builtins
         * CSE to one; the scalar DCE above/below drops unused ones. */
        if (opt_pure_call_cse(ir, fn)) {
            scalar_opt_o1(fn);
            /* acc + t + t becomes acc + 2*t once the duplicate call is a
             * COPY (gcc pure2(x)+pure2(x) lea shape). */
            if (opt_reassoc_add(fn))
                scalar_opt_o1(fn);
        }
        for (int ai = 0; ai < 4 && opt_auto_inc_dec(fn); ai++)
            scalar_opt_o1(fn);
        if (has_loop && opt_move_loop_stores(ir, fn)) {
            scalar_opt_o1(fn);
            if (opt_local_mem(ir, fn))
                scalar_opt_o1(fn);
        }
        if (has_loop && opt_empty_loop_countdown(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_scev_cprop(fn))
            scalar_opt_o1(fn);
        if (has_loop && opt_scev_exit_store(fn))
            scalar_opt_o1(fn);
        if (opt_lifetime_dse(fn))
            scalar_opt_o1(fn);
        if (opt_allocation_dce(fn))
            scalar_opt_o1(fn);
        if (opt_dup_latch_br(fn))
            scalar_opt_o1(fn);
        if (opt_layout_diamond_cross_jmp(fn))
            scalar_opt_o1(fn);
        if (opt_diamond_elide_impossible_exit(fn))
            scalar_opt_o1(fn);
        if (opt_layout_band_fallthrough(fn))
            scalar_opt_o1(fn);
        for (int sc = 0; sc < 4 && opt_sink_cbr_block_copies(fn); sc++)
            scalar_opt_o1(fn);
        if (opt_fold_arm_header_copies(fn))
            scalar_opt_o1(fn);
        for (int fb = 0; fb < 4 && opt_coalesce_fibonacci_add(fn); fb++)
            scalar_opt_o1(fn);
        for (int sx = 0; sx < 4 && opt_select_xor1(fn); sx++)
            scalar_opt_o1(fn);
        for (int ca = 0; ca < 4 && opt_coalesce_inplace_phi_add(fn); ca++)
            scalar_opt_o1(fn);
        for (int rt = 0; rt < 4 && opt_retarget_dying_operand_def(fn); rt++)
            ;
        for (int cx = 0; cx < 4 && opt_coalesce_inplace_phi_bxor(fn); cx++)
            scalar_opt_o1(fn);
        for (int sx = 0; sx < 4 && opt_select_xor1(fn); sx++)
            scalar_opt_o1(fn);
        for (int rt = 0; rt < 4 && opt_retarget_dying_operand_def(fn); rt++)
            ;
        for (int cx = 0; cx < 4 && opt_coalesce_inplace_phi_bxor(fn); cx++)
            scalar_opt_o1(fn);
        if (has_loop && opt_end_add_use_ptr_iv(fn))
            scalar_opt_o1(fn);
        /* After arm COPY fold, re-commute so ifconv BXOR keeps the dying
         * BAND result on lhs (xor into and-result, not into peer phi b). */
        if (opt_commute_dying_lhs(fn))
            scalar_opt_o1(fn);
        if (opt_reorder_blocks(fn))
            scalar_opt_o1(fn);
        if (opt_cbr_same_target(fn))
            scalar_opt_o1(fn);
        for (int sx = 0; sx < 4 && opt_select_xor1(fn); sx++)
            scalar_opt_o1(fn);
        if (g_opt_o2_mode && opt_select_cond_add(fn))
            scalar_opt_o1(fn);
        /* After inlining, IV, GEP distribution and if-conversion, pack
         * adjacent 4-int adds into a 16-byte IR_VADD (SSE paddd). */
        if (g_opt_o2_mode && opt_slp_i32x4(fn))
            scalar_opt_o1(fn);
        opt_pair_divmod(fn);
        for (int st = 0; st < 8 && opt_sched_mask_test(fn); st++)
            ;
    }








    /* Module-level DSE of stores to never-loaded `static` objects runs
     * early (see the call after inlining), before vectorization and
     * load forwarding can hide the loads its escape check keys on. */
    for (size_t i = 0; i < ir->functions.len; i++) {
        IRFunction *fn = &ir->functions.data[i];
        if (fn_has_potential_loop(fn) && opt_empty_loop_countdown(fn))
            scalar_opt_o1(fn);
    }

    /* Module-level: drop unreferenced static functions once calls are
     * inlined (gcc unit-at-a-time).  Before RA so removed bodies never
     * allocate registers. */
    opt_remove_unref_static(ir);

    /* -O1 Phase 3: register allocation per function.

     * Reserve R11 only when the function needs it as codegen scratch
     * (va_arg, ovf, jmp_ptr, apply, clrsb); otherwise keep it allocatable
     * so omit-fp loops stay in caller-saved regs (gcc -O1 ivsr/mem2reg). */
    ra_set_module(ir);
    ra_set_reserve_va_scratch(1);
    ra_set_callee_clobbers(NULL, NULL, NULL, 0);
    for (size_t i = 0; i < ir->functions.len; i++) {
        IRFunction *fn = &ir->functions.data[i];
        ra_set_reserve_va_scratch(fn_needs_r11_scratch(fn));
        if (want_debug) {
            ExtractedMarker *markers = NULL;
            int nmarkers = 0;
            extract_markers(fn, &markers, &nmarkers);
            fn->ra = reg_alloc(fn);
            fn->ra_xmm = reg_alloc_xmm(fn);
            if (nmarkers > 0) reinsert_markers(fn, markers, nmarkers);
            free(markers);
        } else {
            fn->ra = reg_alloc(fn);
            fn->ra_xmm = reg_alloc_xmm(fn);
        }
    }
    if (g_opt_o2_mode && target_current()->arch == TARGET_ARCH_X86_64
        && target_current()->os != TOS_WINDOWS) {
        const char **ipa_names = NULL;
        uint32_t *ipa_gp = NULL;
        uint32_t *ipa_xmm = NULL;
        int ipa_n = opt_build_ipa_clobbers(ir, &ipa_names, &ipa_gp, &ipa_xmm);
        ra_set_callee_clobbers(ipa_names, ipa_gp, ipa_xmm, ipa_n);
        if (ipa_n > 0) {
            for (size_t i = 0; i < ir->functions.len; i++) {
                IRFunction *fn = &ir->functions.data[i];
                ra_set_reserve_va_scratch(fn_needs_r11_scratch(fn));
                ra_result_free(fn->ra);
                ra_result_free(fn->ra_xmm);
                fn->ra = NULL;
                fn->ra_xmm = NULL;
                if (want_debug) {
                    ExtractedMarker *markers = NULL;
                    int nmarkers = 0;
                    extract_markers(fn, &markers, &nmarkers);
                    fn->ra = reg_alloc(fn);
                    fn->ra_xmm = reg_alloc_xmm(fn);
                    if (nmarkers > 0) reinsert_markers(fn, markers, nmarkers);
                    free(markers);
                } else {
                    fn->ra = reg_alloc(fn);
                    fn->ra_xmm = reg_alloc_xmm(fn);
                }
            }
        }
        ra_set_callee_clobbers(NULL, NULL, NULL, 0);
        free((void *)ipa_names);
        free(ipa_gp);
        free(ipa_xmm);
    }
    ra_set_reserve_va_scratch(0);
    ra_set_module(NULL);
    ra_set_o1_mode(0);
}
