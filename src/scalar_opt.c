#include "fakecc/scalar_opt.h"
#include "fakecc/opt.h"
#include "fakecc/cfg.h"
#include "fakecc/common.h"
#include "fakecc/domtree.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ir_op_with_overflow(op) ((op) == IR_ADDO || (op) == IR_SUBO || (op) == IR_MULO)

/* ================================================================== */
/* Internal helpers                                                     */
/* ================================================================== */

/* Const-value cache: an array indexed by value id that caches the integer
 * immediate of each IR_CONST instruction.  Building it is O(n); each lookup
 * is then O(1).  Without it, scalar_constfold / scalar_peephole call
 * const_value() per operand and scan the whole instruction array each time —
 * O(n²), which hangs on functions with many instructions (e.g. large array
 * initialization like 20151204.c's char[32753]). */
typedef struct {
    int64_t *imm;   /* imm[v] = immediate of the CONST defining v, if any */
    char    *valid;  /* valid[v] = 1 if v is a known integer CONST */
    int      cap;    /* allocated size of imm[] / valid[] */
} ConstCache;

static int64_t *g_cc_imm;
static char    *g_cc_valid;
static int     *g_cc_defs;
static int      g_cc_cap;
static const IRFunction *g_cc_fn;
static int      g_cc_fresh;
static int      g_cc_shared;

static void const_cache_invalidate(void) {
    g_cc_fresh = 0;
}

static void const_cache_build(ConstCache *c, const IRFunction *fn) {
    int cap = fn->next_value_id;
    if (cap <= 0) cap = 1;
    if (g_cc_shared && g_cc_fresh && g_cc_fn == fn && cap <= g_cc_cap) {
        c->imm   = g_cc_imm;
        c->valid = g_cc_valid;
        c->cap   = cap;
        return;
    }
    if (cap <= 0) cap = 1;
    if (cap > g_cc_cap) {
        int ncap = g_cc_cap ? g_cc_cap * 2 : 256;
        while (ncap < cap) ncap *= 2;
        g_cc_imm   = xrealloc(g_cc_imm, (size_t)ncap * sizeof(int64_t));
        g_cc_valid = xrealloc(g_cc_valid, (size_t)ncap * sizeof(char));
        g_cc_defs  = xrealloc(g_cc_defs, (size_t)ncap * sizeof(int));
        g_cc_cap   = ncap;
    }
    c->imm   = g_cc_imm;
    c->valid = g_cc_valid;
    c->cap   = cap;
    int *defs = g_cc_defs;
    memset(c->valid, 0, (size_t)cap * sizeof(char));
    memset(defs, 0, (size_t)cap * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_DBG_VALUE) continue;
        if (inst->dst >= 0 && inst->dst < cap
            && !(inst->op >= IR_VADD && inst->op <= IR_VNARROW)) {
            defs[inst->dst]++;
        }
        if (inst->op == IR_CALL) {
            if (inst->b >= 0 && inst->b < cap) defs[inst->b]++;
            if (inst->c >= 0 && inst->c < cap) defs[inst->c]++;
            if (inst->d >= 0 && inst->d < cap) defs[inst->d]++;
        } else if (ir_op_with_overflow(inst->op)
                   && inst->c >= 0 && inst->c < cap) {
            defs[inst->c]++;
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_CONST && !inst->is_float && inst->dst >= 0
            && inst->dst < cap && defs[inst->dst] == 1) {
            c->imm[inst->dst]   = inst->imm;
            c->valid[inst->dst] = 1;
        }
    }
    g_cc_fn = fn;
    g_cc_fresh = 1;
}

static inline void const_cache_lookup(const ConstCache *c, IRValue v, int *found, int64_t *imm) {
    if (v >= 0 && v < c->cap && c->valid[v]) {
        *found = 1;
        *imm = c->imm[v];
    } else {
        *found = 0;
        *imm = 0;
    }
}

static void const_cache_free(ConstCache *c) {
    c->imm = NULL; c->valid = NULL; c->cap = 0;
}

/* Iterate basic-block instruction ranges [start, end) without building a CFG. */
static int scalar_next_block(const IRInstArray *insts, size_t *pos,
                             size_t *out_start, size_t *out_end) {
    size_t i = *pos;
    if (i >= insts->len) return 0;
    size_t start = i;
    while (i < insts->len) {
        IROpcode op = insts->data[i].op;
        if (op == IR_LABEL && i > start) break;
        i++;
        if (op == IR_BR || op == IR_CBR || op == IR_BR_TABLE
            || op == IR_JMP_PTR || op == IR_RETURN)
            break;
    }
    *out_start = start;
    *out_end = i;
    *pos = i;
    return 1;
}

/* Look up the immediate of a CONST defining `v`, or 0 if not a known const.
 * Float CONSTs keep their payload in float_imm, not imm, so they must not be
 * reported as integer constants.  Kept for callers that don't use the cache
 * (e.g. one-off lookups outside hot loops). */
__attribute__((unused))
static int64_t const_value(const IRInstArray *insts, IRValue v, int *found) {
    *found = 0;
    if (v < 0) return 0;
    for (size_t i = 0; i < insts->len; i++) {
        IRInst *inst = &insts->data[i];
        if (inst->dst == v && inst->op == IR_CONST) {
            if (inst->is_float) return 0;
            *found = 1;
            return inst->imm;
        }
    }
    return 0;
}

/* Reduce a folded result to what the hardware would leave in a value of this
 * width and signedness — codegen masks every arithmetic result the same way,
 * and a fold that skips it disagrees with the unfolded code. */
static int64_t trunc_to_width(int64_t v, int width, int is_unsigned) {
    if (width >= 8 || width <= 0) return v;
    uint64_t mask = (width == 1) ? 0xFFULL : (width == 2) ? 0xFFFFULL : 0xFFFFFFFFULL;
    uint64_t u = (uint64_t)v & mask;
    if (is_unsigned) return (int64_t)u;
    uint64_t sign = (mask >> 1) + 1;
    return (u & sign) ? (int64_t)(u | ~mask) : (int64_t)u;
}

static int peephole_o1_mode = 0;

/* Pure integer bit builtins (gcc -ftree-builtin-call-dce set): codegen
 * lowers these to a single instruction sequence over call_args[0] with no
 * call, no memory access and no trap, so at -O1 an unused result is dead.
 * Mirrors the name list in codegen.c (`__builtin_` + clz/ctz/ffs/popcount/
 * parity/clrsb/bswap). */
static int inst_is_pure_bit_builtin(const IRInst *inst) {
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

/* A value-producing instruction is dead if its result is never used and
 * it has no side effects.  Side-effectful: RETURN, STORE, BR, CBR, LABEL,
 * ALLOCA (mem2reg-invariant marker, preserved as no-op codegen), CALL
 * (may have arbitrary side effects). */
static int inst_has_side_effect(const IRInst *inst) {
    if (inst->is_volatile) return 1;
    IROpcode op = inst->op;
    if (op == IR_CALL && peephole_o1_mode && inst_is_pure_bit_builtin(inst))
        return 0;
    return op == IR_RETURN || op == IR_STORE || op == IR_STORE_PTR ||
           op == IR_BR || op == IR_CBR || op == IR_BR_TABLE ||
           op == IR_JMP_PTR || op == IR_LABEL ||
           op == IR_ALLOCA || op == IR_CALL || op == IR_ASM || op == IR_PARAM ||
           (op >= IR_VADD && op <= IR_VDAXPY);
}

/* ================================================================== */
/* scalar_constfold — fold all-constant operands                       */
/* ================================================================== */

int scalar_constfold(IRFunction *fn) {
    int changed = 0;
    ConstCache cc;
    const_cache_build(&cc, fn);
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        switch (inst->op) {
        case IR_ADD:
        case IR_SUB:
        case IR_MUL:
        case IR_DIV:
        case IR_MOD:
        case IR_BAND:
        case IR_BOR:
        case IR_BXOR:
        case IR_SHL:
        case IR_SHR:
        case IR_ROL: {
            int lf, rf;
            int64_t lv, rv;
            const_cache_lookup(&cc, inst->a, &lf, &lv);
            const_cache_lookup(&cc, inst->b, &rf, &rv);
            if (!lf || !rf) break;
            if (inst->is_float) break;
            int w = inst->width ? inst->width : 4;
            int uns = inst->is_unsigned ? 1 : 0;
            /* Fold in the operand domain: an unsigned divide folded as a signed
             * one gives a different answer than the code it replaces. */
            uint64_t lu = (uint64_t)trunc_to_width(lv, w, uns);
            uint64_t ru = (uint64_t)trunc_to_width(rv, w, uns);
            int64_t ls = trunc_to_width(lv, w, uns), rs = trunc_to_width(rv, w, uns);
            /* Avoid UB in constant folding: shift by negative or >= width,
             * and division/modulo by zero. */
            if (inst->op == IR_SHL || inst->op == IR_SHR || inst->op == IR_ROL) {
                if (rs < 0 || rs >= w * 8) continue;
            }
            int64_t result;
            switch (inst->op) {
            case IR_ADD:  result = (int64_t)(lu + ru); break;
            case IR_SUB:  result = (int64_t)(lu - ru); break;
            case IR_MUL:  result = (int64_t)(lu * ru); break;
            case IR_DIV:
                if (rs == 0) continue;
                if (uns) result = (int64_t)(lu / ru);
                else { if (rs == -1) continue; result = ls / rs; }
                break;
            case IR_MOD:
                if (rs == 0) continue;
                if (uns) result = (int64_t)(lu % ru);
                else { if (rs == -1) continue; result = ls % rs; }
                break;
            case IR_BAND: result = (int64_t)(lu & ru); break;
            case IR_BOR:  result = (int64_t)(lu | ru); break;
            case IR_BXOR: result = (int64_t)(lu ^ ru); break;
            case IR_SHL:  result = (int64_t)(lu << rs); break;
            case IR_SHR:  result = uns ? (int64_t)(lu >> rs) : (ls >> rs); break;
            case IR_ROL: {
                unsigned bits = (unsigned)(w * 8);
                unsigned sh = bits ? ((unsigned)rs % bits) : 0;
                result = sh ? (int64_t)((lu << sh) | (lu >> (bits - sh))) : (int64_t)lu;
                break;
            }
            default: continue;
            }
            inst->op = IR_CONST;
            inst->a = -1;
            inst->b = -1;
            inst->imm = trunc_to_width(result, w, uns);
            changed = 1;
            break;
        }
        case IR_NEG:
        case IR_BNOT: {
            int f;
            int64_t v;
            const_cache_lookup(&cc, inst->a, &f, &v);
            if (!f) break;
            if (inst->is_float) break;
            int w = inst->width ? inst->width : 4;
            int uns = inst->is_unsigned ? 1 : 0;
            uint64_t uv = (uint64_t)trunc_to_width(v, w, uns);
            int is_neg = (inst->op == IR_NEG);
            inst->op = IR_CONST;
            inst->a = -1;
            inst->b = -1;
            inst->imm = trunc_to_width((int64_t)(is_neg ? -uv : ~uv), w, uns);
            changed = 1;
            break;
        }
        case IR_EQ:
        case IR_NE:
        case IR_LT:
        case IR_LE:
        case IR_GT:
        case IR_GE: {
            int lf, rf;
            int64_t lv, rv;
            const_cache_lookup(&cc, inst->a, &lf, &lv);
            const_cache_lookup(&cc, inst->b, &rf, &rv);
            if (inst->is_float) break;
            if (lf && !rf) {
                IRValue tmp = inst->a;
                inst->a = inst->b;
                inst->b = tmp;
                switch (inst->op) {
                case IR_LT: inst->op = IR_GT; break;
                case IR_LE: inst->op = IR_GE; break;
                case IR_GT: inst->op = IR_LT; break;
                case IR_GE: inst->op = IR_LE; break;
                default: break;
                }
                changed = 1;
                break;
            }
            if (!lf || !rf) break;
            /* Comparisons in codegen operate on 32-bit or 64-bit registers
             * (never 8/16-bit truncating the RHS, e.g. switch((signed char)i)
             * compared against 255). */
            int w = (inst->width == 8) ? 8 : 4;
            int uns = inst->is_unsigned ? 1 : 0;
            uint64_t lu = (uint64_t)trunc_to_width(lv, w, uns);
            uint64_t ru = (uint64_t)trunc_to_width(rv, w, uns);
            int64_t ls = trunc_to_width(lv, w, uns);
            int64_t rs = trunc_to_width(rv, w, uns);
            int res = 0;
            switch (inst->op) {
            case IR_EQ: res = (lu == ru); break;
            case IR_NE: res = (lu != ru); break;
            case IR_LT: res = uns ? (lu < ru) : (ls < rs); break;
            case IR_LE: res = uns ? (lu <= ru) : (ls <= rs); break;
            case IR_GT: res = uns ? (lu > ru) : (ls > rs); break;
            case IR_GE: res = uns ? (lu >= ru) : (ls >= rs); break;
            default: break;
            }
            inst->op = IR_CONST;
            inst->a = -1;
            inst->b = -1;
            inst->imm = res;
            inst->width = 4;
            inst->is_unsigned = 0;
            changed = 1;
            break;
        }
        case IR_SEXT:
        case IR_ZEXT:
        case IR_TRUNC: {
            int f;
            int64_t v;
            const_cache_lookup(&cc, inst->a, &f, &v);
            if (!f || inst->is_float) break;
            int src_w = (inst->op == IR_TRUNC) ? (inst->width ? inst->width : 4)
                                               : (inst->imm > 0 ? (int)inst->imm : 4);
            int dst_w = inst->width ? inst->width : 8;
            int64_t res;
            if (inst->op == IR_SEXT)
                res = trunc_to_width(trunc_to_width(v, src_w, 0), dst_w, inst->is_unsigned ? 1 : 0);
            else if (inst->op == IR_ZEXT)
                res = trunc_to_width(trunc_to_width(v, src_w, 1), dst_w, inst->is_unsigned ? 1 : 0);
            else
                res = trunc_to_width(v, dst_w, inst->is_unsigned ? 1 : 0);
            inst->op = IR_CONST;
            inst->a = -1;
            inst->b = -1;
            inst->imm = res;
            changed = 1;
            break;
        }
        default:
            break;
        }
    }
    const_cache_free(&cc);
    return changed;
}

/* A branch back to a label already seen, or an indirect jump.  Line
 * anchors are only kept in straight-line functions: a nop per eliminated
 * assignment inside a loop would land on the timed path. */
static int fn_has_backedge(const IRFunction *fn) {
    int max_lbl = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL && in->imm > max_lbl) max_lbl = (int)in->imm;
        else if (in->op == IR_BR_TABLE || in->op == IR_JMP_PTR) return 1;
    }
    if (max_lbl < 0) return 0;
    if (max_lbl > 100000) return 1;
    static char *g_be_seen;
    static int g_be_seen_cap;
    if (max_lbl + 1 > g_be_seen_cap) {
        int nc = g_be_seen_cap ? g_be_seen_cap * 2 : 256;
        while (nc < max_lbl + 1) nc *= 2;
        g_be_seen = xrealloc(g_be_seen, (size_t)nc);
        g_be_seen_cap = nc;
    }
    char *seen = g_be_seen;
    memset(seen, 0, (size_t)max_lbl + 1);
    int back = 0;
    for (size_t i = 0; i < fn->insts.len && !back; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL && in->imm >= 0 && in->imm <= max_lbl)
            seen[in->imm] = 1;
        else if (in->op == IR_BR) {
            if (in->imm >= 0 && in->imm <= max_lbl && seen[in->imm]) back = 1;
        } else if (in->op == IR_CBR) {
            if ((in->imm >= 0 && in->imm <= max_lbl && seen[in->imm])
                || (in->b >= 0 && in->b <= max_lbl && seen[in->b]))
                back = 1;
        }
    }
    return back;
}

/* Keep one otherwise-dead integer CONST per source line that no surviving
 * instruction carries.  Codegen turns that CONST into a single nop so
 * `next` still stops on the line.  The decision uses source locations,
 * not debug markers, so -g and non-g keep the same instructions. */
static void dce_keep_line_anchors(IRFunction *fn, char *live_inst, size_t ni) {
    if (fn_has_backedge(fn)) return;
    int max_line = 0;
    for (size_t i = 0; i < ni; i++) {
        int line = fn->insts.data[i].loc.line;
        if (line > max_line) max_line = line;
    }
    if (max_line <= 0 || max_line > 1000000) return;
    char *covered = xmalloc((size_t)max_line + 1);
    memset(covered, 0, (size_t)max_line + 1);
    for (size_t i = 0; i < ni; i++) {
        if (!live_inst[i]) continue;
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_DBG_VALUE) continue;
        if (in->loc.line > 0 && in->loc.line <= max_line)
            covered[in->loc.line] = 1;
    }
    for (size_t i = 0; i < ni; i++) {
        if (live_inst[i]) continue;
        const IRInst *in = &fn->insts.data[i];
        if (in->op != IR_CONST || in->is_float) continue;
        int line = in->loc.line;
        if (line <= 0 || line > max_line || covered[line]) continue;
        live_inst[i] = 1;
        covered[line] = 1;
    }
    free(covered);
}

/* ================================================================== */
/* scalar_dce — dead code elimination                                  */
/* ================================================================== */

/* An integer constant that some non-debug instruction reads.  A later
 * fold can delete that read; the flag still says the constant was a real
 * value, so debug info may keep it.  A store nobody ever loads does not
 * get the flag and must stay optimized out. */
#define mark_int_const_use(fn, defi, nv, v) do {     IRValue _mv = (v);     if (_mv >= 0 && _mv < (nv)) {         int _mdi = (defi)[_mv];         if (_mdi >= 0) (fn)->insts.data[_mdi].alloca_bytes = 1;     } } while (0)

static int *g_muic_defi;
static int  g_muic_cap;

static void mark_used_int_consts(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0) return;
    if (nv > g_muic_cap) {
        int ncap = g_muic_cap ? g_muic_cap * 2 : 256;
        while (ncap < nv) ncap *= 2;
        g_muic_defi = xrealloc(g_muic_defi, (size_t)ncap * sizeof(int));
        g_muic_cap = ncap;
    }
    int *defi = g_muic_defi;
    for (int i = 0; i < nv; i++) defi[i] = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CONST && (!in->is_float || in->width == 0 || in->width == 4 || in->width == 8)
            && in->dst >= 0 && in->dst < nv)
            defi[in->dst] = (int)i;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_DBG_VALUE || in->op == IR_LABEL || in->op == IR_BR)
            continue;
        mark_int_const_use(fn, defi, nv, in->a);
        if (in->op != IR_CBR && in->op != IR_CALL)
            mark_int_const_use(fn, defi, nv, in->b);
        if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2)
            mark_int_const_use(fn, defi, nv, in->c);
        if (in->op == IR_RETURN)
            mark_int_const_use(fn, defi, nv, in->d);
        if (in->op == IR_CALL)
            mark_int_const_use(fn, defi, nv, in->call_callee);
        if ((in->op == IR_CALL || in->op == IR_ASM) && in->call_args) {
            for (int k = 0; k < in->call_nargs; k++)
                mark_int_const_use(fn, defi, nv, in->call_args[k]);
        }
    }
}

/* Mark-and-sweep DCE for -O1: eliminates dead values AND dead phi cycles
 * (e.g. loop-carried copies of variables never read after the loop). */
static int scalar_dce_o1(IRFunction *fn) {
    int nv = fn->next_value_id;
    size_t ni = fn->insts.len;
    if (ni == 0 || nv <= 0) return 0;
    for (size_t i = 0; i < ni; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= nv) nv = in->dst + 1;
        if (in->op != IR_LABEL && in->op != IR_BR) {
            if (in->a >= nv) nv = in->a + 1;
            if (in->op != IR_CBR && in->op != IR_CALL && in->b >= nv) nv = in->b + 1;
        }
    }
    if (nv > fn->next_value_id) fn->next_value_id = nv;

    static char  *g_dce_live_inst;
    static int   *g_dce_wl;
    static size_t g_dce_ni_cap;
    static char  *g_dce_live_val;
    static int   *g_dce_def_head;
    static int    g_dce_nv_cap;
    static int   *g_dce_def_next;
    static int   *g_dce_def_inst;
    static size_t g_dce_edge_cap;

    if (ni > g_dce_ni_cap) {
        size_t ncap = g_dce_ni_cap ? g_dce_ni_cap * 2 : 512;
        while (ncap < ni) ncap *= 2;
        g_dce_live_inst = xrealloc(g_dce_live_inst, ncap);
        g_dce_wl = xrealloc(g_dce_wl, ncap * sizeof(int));
        g_dce_ni_cap = ncap;
    }
    if (nv > g_dce_nv_cap) {
        int ncap = g_dce_nv_cap ? g_dce_nv_cap * 2 : 256;
        while (ncap < nv) ncap *= 2;
        g_dce_live_val = xrealloc(g_dce_live_val, (size_t)ncap);
        g_dce_def_head = xrealloc(g_dce_def_head, (size_t)ncap * sizeof(int));
        g_dce_nv_cap = ncap;
    }

    char *live_inst = g_dce_live_inst;
    char *live_val = g_dce_live_val;
    memset(live_inst, 0, ni);
    memset(live_val, 0, (size_t)nv);

    /* Build val -> list of defining instruction indices (supports multi-def phis). */
    size_t max_edges = 0;
    for (size_t i = 0; i < ni; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv) max_edges++;
        if (in->op == IR_CALL) max_edges += 3;
        else if (ir_op_with_overflow(in->op)) max_edges++;
    }
    if (max_edges == 0) max_edges = 1;
    if (max_edges > g_dce_edge_cap) {
        size_t ncap = g_dce_edge_cap ? g_dce_edge_cap * 2 : 512;
        while (ncap < max_edges) ncap *= 2;
        g_dce_def_next = xrealloc(g_dce_def_next, ncap * sizeof(int));
        g_dce_def_inst = xrealloc(g_dce_def_inst, ncap * sizeof(int));
        g_dce_edge_cap = ncap;
    }
    int *def_head = g_dce_def_head;
    int *def_next = g_dce_def_next;
    int *def_inst = g_dce_def_inst;
    for (int v = 0; v < nv; v++) def_head[v] = -1;
    int edge_cnt = 0;

    for (size_t i = 0; i < ni; i++) {
        const IRInst *in = &fn->insts.data[i];
        int is_vec = ((in->op >= IR_VADD && in->op <= IR_VDAXPY));
        if (in->dst >= 0 && in->dst < nv && !is_vec) {
            def_inst[edge_cnt] = (int)i;
            def_next[edge_cnt] = def_head[in->dst];
            def_head[in->dst] = edge_cnt++;
        }
        if (in->op == IR_CALL) {
            IRValue rv[3] = { in->b, in->c, in->d };
            for (int r = 0; r < 3; r++) {
                if (rv[r] >= 0 && rv[r] < nv) {
                    def_inst[edge_cnt] = (int)i;
                    def_next[edge_cnt] = def_head[rv[r]];
                    def_head[rv[r]] = edge_cnt++;
                }
            }
        } else if (ir_op_with_overflow(in->op) && in->c >= 0 && in->c < nv) {
            def_inst[edge_cnt] = (int)i;
            def_next[edge_cnt] = def_head[in->c];
            def_head[in->c] = edge_cnt++;
        }
    }

    int *wl = g_dce_wl;
    size_t wl_len = 0;

    /* Seed with all side-effectful / control-flow / marker instructions. */
    for (size_t i = 0; i < ni; i++) {
        const IRInst *in = &fn->insts.data[i];
        int root = inst_has_side_effect(in)
                   || in->op == IR_DBG_VALUE
                   || in->op == IR_DYN_ALLOCA
                   || in->op == IR_STACK_SAVE
                   || in->op == IR_STACK_RESTORE
                   || in->op == IR_LONGJMP
                   || in->dst < 0;
        if (root) {
            live_inst[i] = 1;
            wl[wl_len++] = (int)i;
        }
    }

    while (wl_len > 0) {
        int idx = wl[--wl_len];
        const IRInst *in = &fn->insts.data[idx];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
            continue;

        IRValue uses_buf[8];
        int nuses = 0;
        if (in->op != IR_ADDR && in->a >= 0 && in->a < nv) uses_buf[nuses++] = in->a;
        if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
            && in->b >= 0 && in->b < nv)
            uses_buf[nuses++] = in->b;
        if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2) {
            if (in->c >= 0 && in->c < nv) uses_buf[nuses++] = in->c;
            if (in->op == IR_RETURN && in->d >= 0 && in->d < nv)
                uses_buf[nuses++] = in->d;
        }
        if (((in->op >= IR_VADD && in->op <= IR_VDAXPY))
            && in->dst >= 0 && in->dst < nv)
            uses_buf[nuses++] = in->dst;
        if (in->op == IR_CALL && in->call_callee >= 0 && in->call_callee < nv)
            uses_buf[nuses++] = in->call_callee;

        for (int u = 0; u < nuses; u++) {
            IRValue v = uses_buf[u];
            if (!live_val[v]) {
                live_val[v] = 1;
                for (int e = def_head[v]; e >= 0; e = def_next[e]) {
                    int di = def_inst[e];
                    if (!live_inst[di]) {
                        live_inst[di] = 1;
                        wl[wl_len++] = di;
                    }
                }
            }
        }
        if (in->op == IR_CALL || in->op == IR_ASM) {
            for (int k = 0; k < in->call_nargs; k++) {
                IRValue v = in->call_args[k];
                if (v >= 0 && v < nv && !live_val[v]) {
                    live_val[v] = 1;
                    for (int e = def_head[v]; e >= 0; e = def_next[e]) {
                        int di = def_inst[e];
                        if (!live_inst[di]) {
                            live_inst[di] = 1;
                            wl[wl_len++] = di;
                        }
                    }
                }
            }
        }
    }

    /* Before dropping dead IR_ADDR(slot) instructions, preserve the alloca
     * slot on any IR_DBG_VALUE referencing that IR_ADDR so DWARF can still
     * emit DBG_LOC_FBREG_VALUE without keeping the IR_ADDR alive. */
    for (size_t i = 0; i < ni; i++) {
        IRInst *dv = &fn->insts.data[i];
        if (dv->op != IR_DBG_VALUE || dv->d == 2) continue;
        if (dv->a < 0 || dv->a >= nv) continue;
        int di = def_head[dv->a];
        if (di >= 0 && def_next[di] < 0) {
            int idx = def_inst[di];
            IRInst *def = &fn->insts.data[idx];
            if (def->op == IR_CONST && (!def->is_float || def->width == 0 || def->width == 4 || def->width == 8)) {
                /* A constant somebody actually computed with stays visible
                 * after folding deletes the read.  A store that nothing
                 * loaded is not a value, even when a line anchor keeps the
                 * CONST so the line still has a PC. */
                if (live_inst[idx] || def->alloca_bytes) {
                    if (def->is_float) {
                        if (def->width == 4) {
                            double dval = 0.0;
                            memcpy(&dval, &def->float_imm, 8);
                            float fval = (float)dval;
                            uint32_t fbits = 0;
                            memcpy(&fbits, &fval, 4);
                            dv->float_imm = (int64_t)(uint64_t)fbits;
                        } else {
                            dv->float_imm = def->float_imm;
                        }
                    } else {
                        int64_t scale = (dv->d == 3 && dv->float_imm > 1) ? dv->float_imm : 1;
                        dv->float_imm = (scale > 1) ? (def->imm / scale) : def->imm;
                    }
                    dv->is_unsigned = def->is_unsigned;
                    dv->a = -1;
                    dv->b = -1;
                    dv->d = 2;
                } else {
                    dv->a = -1;
                    dv->b = -1;
                    dv->d = 0;
                }
            } else if (!live_inst[idx] && def->op == IR_ADDR) {
                dv->b = def->a;
                dv->a = -1;
                dv->d = 1;
            }
        }
    }

    dce_keep_line_anchors(fn, live_inst, ni);

    int changed = 0;
    size_t w = 0;
    for (size_t i = 0; i < ni; i++) {
        if (!live_inst[i]) {
            changed = 1;
            continue;
        }
        if (w != i) fn->insts.data[w] = fn->insts.data[i];
        w++;
    }
    fn->insts.len = w;

    return changed;
}

int scalar_dce(IRFunction *fn) {
    /* Mark which dst values are used as a source operand.
     * IR_CBR's `b` field is a label id, not a value; IR_LABEL/IR_BR have
     * no value operands at all.  IR_CALL has additional args in call_args. */
    static char *g_dce_used;
    static int g_dce_used_cap;
    if (fn->next_value_id > g_dce_used_cap) {
        int nc = g_dce_used_cap ? g_dce_used_cap * 2 : 256;
        while (nc < fn->next_value_id) nc *= 2;
        g_dce_used = xrealloc(g_dce_used, (size_t)nc);
        g_dce_used_cap = nc;
    }
    char *used = g_dce_used;
    memset(used, 0, (size_t)fn->next_value_id);
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_LABEL || inst->op == IR_BR) continue;
        /* A debug marker must not keep a value alive, or -g would suppress
         * dead-code elimination and change the generated code. */
        if (inst->op == IR_DBG_VALUE) continue;
        if (inst->a >= 0 && inst->a < fn->next_value_id) used[inst->a] = 1;
        if (inst->op != IR_CBR && inst->op != IR_CALL &&
            inst->b >= 0 && inst->b < fn->next_value_id) used[inst->b] = 1;
        /* Vector SIMD ops store through `dst` — keep the address alive. */
        if (((inst->op >= IR_VADD && inst->op <= IR_VDAXPY))
            && inst->dst >= 0 && inst->dst < fn->next_value_id)
            used[inst->dst] = 1;
        /* An IR_RETURN's c and d are the third/fourth wide-HFA eightbytes;
         * mark them used so the loads that produce them survive. */
        if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
            if (inst->c >= 0 && inst->c < fn->next_value_id) used[inst->c] = 1;
            if (inst->op == IR_RETURN && inst->d >= 0 && inst->d < fn->next_value_id)
                used[inst->d] = 1;
        }
        if (inst->op == IR_CALL || inst->op == IR_ASM) {
            for (int k = 0; k < inst->call_nargs; k++) {
                int v = inst->call_args[k];
                if (v >= 0 && v < fn->next_value_id) used[v] = 1;
            }
            /* Indirect calls use call_callee — keep it alive. */
            if (inst->call_callee >= 0 && inst->call_callee < fn->next_value_id)
                used[inst->call_callee] = 1;
        }
    }

    /* Rebuild dropping unused side-effect-free instructions. */
    IRInstArray out;
    out.data = NULL; out.len = 0; out.cap = 0;
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (!inst_has_side_effect(inst) && inst->dst >= 0 &&
            inst->dst < fn->next_value_id && !used[inst->dst]
            && !(ir_op_with_overflow(inst->op) && inst->c >= 0
                 && inst->c < fn->next_value_id && used[inst->c])) {
            changed = 1;
            continue;
        }
        if (out.len >= out.cap) {
            out.cap = out.cap ? out.cap * 2 : 16;
            out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
        }
        out.data[out.len++] = *inst;
    }
    if (changed) {
        free(fn->insts.data);
        fn->insts = out;
    } else {
        free(out.data);
    }
    return changed;
}

/* ================================================================== */
/* scalar_peephole — local simplifications                             */
/* ================================================================== */

static int exact_log2_u64(uint64_t x) {
    if (x == 0 || (x & (x - 1)) != 0) return -1;
    int s = 0;
    while (x > 1) { x >>= 1; s++; }
    return s;
}

/* Build single-def map: def_at[v] = instruction index if defined once,
 * -1 if never defined, -2 if defined more than once. */
static int *g_udef_map;
static int  g_udef_cap;

static int *build_unique_def_map(const IRFunction *fn) {
    int nv = fn->next_value_id;
    int need = nv > 0 ? nv : 1;
    if (need > g_udef_cap) {
        int nc = g_udef_cap ? g_udef_cap * 2 : 256;
        while (nc < need) nc *= 2;
        g_udef_map = xrealloc(g_udef_map, (size_t)nc * sizeof(int));
        g_udef_cap = nc;
    }
    int *m = g_udef_map;
    memset(m, -1, (size_t)need * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        int is_vec_st = ((in->op >= IR_VADD && in->op <= IR_VDAXPY));
        if (in->dst >= 0 && in->dst < nv && !is_vec_st)
            m[in->dst] = (m[in->dst] == -1) ? (int)i : -2;
        if (in->op == IR_CALL) {
            if (in->b >= 0 && in->b < nv) m[in->b] = (m[in->b] == -1) ? (int)i : -2;
            if (in->c >= 0 && in->c < nv) m[in->c] = (m[in->c] == -1) ? (int)i : -2;
            if (in->d >= 0 && in->d < nv) m[in->d] = (m[in->d] == -1) ? (int)i : -2;
        } else if (ir_op_with_overflow(in->op)) {
            if (in->c >= 0 && in->c < nv) m[in->c] = (m[in->c] == -1) ? (int)i : -2;
        }
    }
    return m;
}

/* True if value `v` is safe to read at `use_i` given it was read at `src_i`:
 * either single-def SSA, or no label/branch/redef of `v` between src_i and use_i. */
static int val_safe_between(const IRFunction *fn, const int *udef, IRValue v,
                            size_t src_i, size_t use_i) {
    if (v < 0 || v >= fn->next_value_id) return 0;
    if (udef[v] >= 0) return 1;
    if (src_i >= use_i) return 0;
    for (size_t k = src_i + 1; k < use_i; k++) {
        const IRInst *in = &fn->insts.data[k];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
            || in->op == IR_BR_TABLE || in->op == IR_JMP_PTR)
            return 0;
        if (in->dst == v) return 0;
        if (in->op == IR_CALL && (in->b == v || in->c == v || in->d == v)) return 0;
        if (ir_op_with_overflow(in->op) && in->c == v) return 0;
    }
    return 1;
}

/* Match 64-bit packed pair: BOR(ZEXT32(lo), SHL(ZEXT32/SEXT32(hi), 32))
 * (operands of BOR in either order).  Returns 1 on match. */
static int match_pack32_pair(const IRFunction *fn, const int *udef,
                             const ConstCache *cc, IRValue v,
                             IRValue *lo_out, IRValue *hi_out,
                             size_t *lo_i_out, size_t *hi_i_out) {
    if (v < 0 || v >= fn->next_value_id || udef[v] < 0) return 0;
    const IRInst *bor = &fn->insts.data[udef[v]];
    if (bor->op != IR_BOR || bor->is_float || bor->width != 8) return 0;
    IRValue sides[2] = { bor->a, bor->b };
    for (int s = 0; s < 2; s++) {
        IRValue lv = sides[s], rv = sides[1 - s];
        if (lv < 0 || lv >= fn->next_value_id || udef[lv] < 0) continue;
        if (rv < 0 || rv >= fn->next_value_id || udef[rv] < 0) continue;
        const IRInst *li = &fn->insts.data[udef[lv]];
        const IRInst *ri = &fn->insts.data[udef[rv]];
        if (li->op != IR_ZEXT || li->imm != 4 || li->width != 8) continue;
        if (ri->op != IR_SHL || ri->is_float || ri->width != 8) continue;
        int sf; int64_t sv;
        const_cache_lookup(cc, ri->b, &sf, &sv);
        if (!sf || sv != 32) continue;
        IRValue sh_src = ri->a;
        if (sh_src < 0 || sh_src >= fn->next_value_id || udef[sh_src] < 0) continue;
        const IRInst *hi_ext = &fn->insts.data[udef[sh_src]];
        if ((hi_ext->op == IR_ZEXT || hi_ext->op == IR_SEXT) && hi_ext->imm == 4
            && hi_ext->width == 8) {
            *lo_out = li->a;
            *hi_out = hi_ext->a;
            *lo_i_out = (size_t)udef[lv];
            *hi_i_out = (size_t)udef[sh_src];
            return 1;
        }
    }
    return 0;
}

/* `fn` has no value_is_float accessor here; duplicate the meta check. */
static int opt_like_float(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_is_float || v < 0 || v >= fn->value_meta_cap) return 0;
    return fn->value_is_float[v] != 0;
}

/* SELECT(NE(x,0), t, f) tests the same zero flag as SELECT(x, t, f).
 * Folding away the boolean avoids a setcc in front of every cmov. */
static int peephole_select(IRFunction *fn, const ConstCache *cc, const int *udef,
                           IRInst *inst) {
    if (!udef || inst->op != IR_SELECT || inst->is_float || inst->c < 0)
        return 0;
    int nv = fn->next_value_id;
    if (inst->c >= nv || udef[inst->c] < 0) return 0;
    const IRInst *cmp = &fn->insts.data[udef[inst->c]];
    if ((cmp->op == IR_EQ || cmp->op == IR_NE) && !cmp->is_float) {
        int af = 0, bf = 0;
        int64_t av = 0, bv = 0;
        const_cache_lookup(cc, cmp->a, &af, &av);
        const_cache_lookup(cc, cmp->b, &bf, &bv);
        IRValue nz = -1;
        if (af && av == 0 && cmp->b >= 0 && !opt_like_float(fn, cmp->b))
            nz = cmp->b;
        else if (bf && bv == 0 && cmp->a >= 0 && !opt_like_float(fn, cmp->a))
            nz = cmp->a;
        if (nz >= 0) {
            if (cmp->op == IR_EQ) {
                IRValue tmp = inst->a;
                inst->a = inst->b;
                inst->b = tmp;
            }
            inst->c = nz;
            return 1;
        }
    }
    return 0;
}

static IRValue strip_cast_v(const IRFunction *fn, const int *udef, IRValue v) {
    int nv = fn->next_value_id;
    for (int d = 0; d < 6 && v >= 0 && v < nv && udef[v] >= 0; d++) {
        const IRInst *in = &fn->insts.data[udef[v]];
        if (in->op != IR_COPY && in->op != IR_SEXT && in->op != IR_ZEXT
            && in->op != IR_TRUNC)
            break;
        v = in->a;
    }
    return v;
}

/* (x != imm) ? (x - imm) : 0  is zero exactly when x == imm.
 * A later test of that select against zero is the compare itself; the
 * subtract/cmov chain is only there because if-conversion materialized
 * a memcmp difference that the caller immediately tests. */
static int peephole_select_diff(IRFunction *fn, const ConstCache *cc, const int *udef) {
    int nv = fn->next_value_id;
    int changed = 0;
    for (size_t si = 0; si < fn->insts.len; si++) {
        IRInst *sel = &fn->insts.data[si];
        if (sel->op != IR_SELECT || sel->is_float || sel->dst < 0 || sel->c < 0)
            continue;
        if (sel->c >= nv || udef[sel->c] < 0) continue;
        int af = 0, bf = 0;
        int64_t av = 0, bv = 0;
        const_cache_lookup(cc, sel->a, &af, &av);
        const_cache_lookup(cc, sel->b, &bf, &bv);
        IRValue diff = -1;
        int diff_is_true = 0;
        if (bf && bv == 0 && !(af && av == 0)) {
            diff = sel->a;
            diff_is_true = 1;
        } else if (af && av == 0 && !(bf && bv == 0)) {
            diff = sel->b;
            diff_is_true = 0;
        } else {
            continue;
        }
        if (diff < 0 || diff >= nv || udef[diff] < 0) continue;
        const IRInst *sub = &fn->insts.data[udef[diff]];
        if (sub->op != IR_SUB || sub->is_float) continue;
        int saf = 0, sbf = 0;
        int64_t sav = 0, sbv = 0;
        const_cache_lookup(cc, sub->a, &saf, &sav);
        const_cache_lookup(cc, sub->b, &sbf, &sbv);
        IRValue var = -1;
        int64_t imm = 0;
        if (sbf && !saf) {
            var = sub->a;
            imm = sbv;
        } else if (saf && !sbf) {
            var = sub->b;
            imm = sav;
        } else {
            continue;
        }
        if (imm < 0 || imm > 127) continue;
        IRValue root = strip_cast_v(fn, udef, var);
        const IRInst *cond = &fn->insts.data[udef[sel->c]];
        if ((cond->op != IR_EQ && cond->op != IR_NE) || cond->is_float) continue;
        int caf = 0, cbf = 0;
        int64_t cav = 0, cbv = 0;
        const_cache_lookup(cc, cond->a, &caf, &cav);
        const_cache_lookup(cc, cond->b, &cbf, &cbv);
        IRValue cvar = -1, cimm_v = -1;
        int64_t cimm = 0;
        if (cbf && !caf) {
            cvar = cond->a;
            cimm = cbv;
            cimm_v = cond->b;
        } else if (caf && !cbf) {
            cvar = cond->b;
            cimm = cav;
            cimm_v = cond->a;
        } else {
            continue;
        }
        if (cimm != imm) continue;
        if (strip_cast_v(fn, udef, cvar) != root) continue;
        int zero_means_eq = (diff_is_true && cond->op == IR_NE)
                         || (!diff_is_true && cond->op == IR_EQ);

        /* Follow a single-def copy so the compare of the if-converted phi
         * is rewritten, not only a direct use of the select. */
        IRValue tested = sel->dst;
        int copy_i = -1;
        int nuse = 0, ncmp = 0;
        int cmp_at[8];
        for (size_t ui = 0; ui < fn->insts.len; ui++) {
            if (ui == si) continue;
            const IRInst *u = &fn->insts.data[ui];
            int uses = (u->a == sel->dst) || (u->b == sel->dst)
                    || (u->op == IR_SELECT && u->c == sel->dst)
                    || (u->op == IR_RETURN && (u->c == sel->dst || u->d == sel->dst));
            if (!uses) continue;
            nuse++;
            if (u->op == IR_COPY && u->a == sel->dst && u->dst >= 0)
                copy_i = (int)ui;
        }
        if (nuse == 1 && copy_i >= 0) {
            IRValue cd = fn->insts.data[copy_i].dst;
            int defs = 0;
            for (size_t ui = 0; ui < fn->insts.len; ui++)
                if (fn->insts.data[ui].dst == cd) defs++;
            if (defs == 1) tested = cd;
            else continue;
        } else if (nuse != 0) {
            tested = sel->dst;
        } else {
            continue;
        }

        nuse = 0;
        ncmp = 0;
        for (size_t ui = 0; ui < fn->insts.len; ui++) {
            IRInst *u = &fn->insts.data[ui];
            if ((size_t)copy_i == ui) continue;
            int uses = (u->a == tested) || (u->b == tested)
                    || (u->op == IR_SELECT && u->c == tested)
                    || ((u->op == IR_RETURN || u->op == IR_SELECT) && u->c == tested);
            if (!uses) continue;
            nuse++;
            int zf = 0, of = 0;
            int64_t zv = 0, ov = 0;
            const_cache_lookup(cc, u->a == tested ? u->b : u->a, &zf, &zv);
            const_cache_lookup(cc, u->a == tested ? u->a : u->b, &of, &ov);
            (void)of; (void)ov;
            if ((u->op == IR_EQ || u->op == IR_NE) && !u->is_float && zf && zv == 0
                && ncmp < 8) {
                cmp_at[ncmp++] = (int)ui;
            }
        }
        if (nuse == 0 || ncmp != nuse) continue;
        for (int k = 0; k < ncmp; k++) {
            IRInst *u = &fn->insts.data[cmp_at[k]];
            int want_eq = (u->op == IR_EQ) ? zero_means_eq : !zero_means_eq;
            u->op = want_eq ? IR_EQ : IR_NE;
            u->a = cvar;
            u->b = cimm_v;
            u->is_float = 0;
            u->is_unsigned = cond->is_unsigned;
            u->width = cond->width > 0 ? cond->width : u->width;
            changed = 1;
        }
    }
    return changed;
}

static uint64_t scalar_possible_bits(const IRFunction *fn, const int *udef,
                                     const ConstCache *cc, IRValue v,
                                     int depth) {
    if (depth > 8 || v < 0 || v >= fn->next_value_id) return ~(uint64_t)0;
    int cf = 0; int64_t cv = 0;
    const_cache_lookup(cc, v, &cf, &cv);
    if (cf) {
        int cw = (fn->value_width && v < fn->value_meta_cap && fn->value_width[v] > 0)
                 ? fn->value_width[v] : 8;
        uint64_t cm = (cw >= 8) ? ~(uint64_t)0 : (((uint64_t)1 << (cw * 8)) - 1);
        return (uint64_t)cv & cm;
    }
    if (!udef || udef[v] < 0) {
        if (fn->value_width && fn->value_is_unsigned && v < fn->value_meta_cap) {
            int vw = fn->value_width[v];
            if (vw > 0 && vw < 8 && (fn->value_is_unsigned[v] || vw == 4))
                return ((uint64_t)1 << (vw * 8)) - 1;
        }
        return ~(uint64_t)0;
    }
    const IRInst *d = &fn->insts.data[udef[v]];
    if (d->is_float) return ~(uint64_t)0;
    int w = d->width > 0 ? d->width : 4;
    uint64_t wmask = (w >= 8) ? ~(uint64_t)0 : (((uint64_t)1 << (w * 8)) - 1);
    switch (d->op) {
    case IR_CONST:
        return (uint64_t)d->imm & wmask;
    case IR_COPY:
        return scalar_possible_bits(fn, udef, cc, d->a, depth + 1) & wmask;
    case IR_ZEXT: {
        int sw = (int)d->imm;
        uint64_t sm = (sw > 0 && sw < 8) ? (((uint64_t)1 << (sw * 8)) - 1) : ~(uint64_t)0;
        return scalar_possible_bits(fn, udef, cc, d->a, depth + 1) & sm & wmask;
    }
    case IR_TRUNC:
        if (d->is_unsigned)
            return scalar_possible_bits(fn, udef, cc, d->a, depth + 1) & wmask;
        return ~(uint64_t)0;
    case IR_BAND:
        return scalar_possible_bits(fn, udef, cc, d->a, depth + 1)
             & scalar_possible_bits(fn, udef, cc, d->b, depth + 1) & wmask;
    case IR_BOR:
    case IR_BXOR:
        return (scalar_possible_bits(fn, udef, cc, d->a, depth + 1)
              | scalar_possible_bits(fn, udef, cc, d->b, depth + 1)) & wmask;
    case IR_SHR:
        if (d->is_unsigned) {
            int sf = 0; int64_t sv = 0;
            const_cache_lookup(cc, d->b, &sf, &sv);
            if (sf && sv >= 0 && sv < 64)
                return (scalar_possible_bits(fn, udef, cc, d->a, depth + 1) & wmask) >> sv;
            return wmask;
        }
        return ~(uint64_t)0;
    case IR_SHL: {
        int sf = 0; int64_t sv = 0;
        const_cache_lookup(cc, d->b, &sf, &sv);
        if (sf && sv >= 0 && sv < 64)
            return (scalar_possible_bits(fn, udef, cc, d->a, depth + 1) << sv) & wmask;
        return (d->is_unsigned || w == 4 || w == 8) ? wmask : ~(uint64_t)0;
    }
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
        return 1ULL;
    case IR_LOAD:
    case IR_LOAD_PTR:
        return (d->is_unsigned || w == 4 || w == 8) ? wmask : ~(uint64_t)0;
    default:
        return (d->is_unsigned || w == 4 || w == 8) ? wmask : ~(uint64_t)0;
    }
}

/* Canonicalize unsigned wraparound comparisons against +1:
 *   (x + 1) <u  x  ->  x == ~0u
 *   (x + 1) >=u x  ->  x != ~0u
 *   x >u (x + 1)   ->  x == ~0u
 *   x <=u (x + 1)  ->  x != ~0u
 * Lets downstream branch-probability / if-conversion see a rare equality
 * against a constant instead of an opaque variable-vs-variable compare. */
static int peephole_uwrap_cmp(IRFunction *fn, const ConstCache *cc, const int *udef) {
    int nv = fn->next_value_id;
    int any = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (!in->is_unsigned || in->is_float) continue;
        if (in->op != IR_LT && in->op != IR_GE && in->op != IR_GT && in->op != IR_LE)
            continue;
        if (in->width != 1 && in->width != 2 && in->width != 4 && in->width != 8)
            continue;
        if (in->a < 0 || in->a >= nv || in->b < 0 || in->b >= nv) continue;
        IRValue add_v = (in->op == IR_LT || in->op == IR_GE) ? in->a : in->b;
        IRValue x = (in->op == IR_LT || in->op == IR_GE) ? in->b : in->a;
        if (udef[add_v] < 0) continue;
        const IRInst *da = &fn->insts.data[udef[add_v]];
        if (da->op != IR_ADD || da->is_float || da->width != in->width) continue;
        int ok = 0;
        int f = 0; int64_t cv = 0;
        if (da->a == x && da->b >= 0) { const_cache_lookup(cc, da->b, &f, &cv); if (f && cv == 1) ok = 1; }
        else if (da->b == x && da->a >= 0) { const_cache_lookup(cc, da->a, &f, &cv); if (f && cv == 1) ok = 1; }
        if (ok && val_safe_between(fn, udef, x, (size_t)udef[add_v], i)) {
            any = 1;
            break;
        }
    }
    if (!any) return 0;

    IRInstArray out = { NULL, 0, 0 };
    out.cap = fn->insts.len + 16;
    out.data = xmalloc(out.cap * sizeof(IRInst));
    int changed = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst in = fn->insts.data[i];
        int match = 0;
        IRValue x = -1;
        IROpcode new_op = IR_EQ;
        if (in.is_unsigned && !in.is_float
            && (in.op == IR_LT || in.op == IR_GE || in.op == IR_GT || in.op == IR_LE)
            && (in.width == 1 || in.width == 2 || in.width == 4 || in.width == 8)
            && in.a >= 0 && in.a < nv && in.b >= 0 && in.b < nv) {
            IRValue add_v = (in.op == IR_LT || in.op == IR_GE) ? in.a : in.b;
            x = (in.op == IR_LT || in.op == IR_GE) ? in.b : in.a;
            if (udef[add_v] >= 0) {
                const IRInst *da = &fn->insts.data[udef[add_v]];
                if (da->op == IR_ADD && !da->is_float && da->width == in.width) {
                    int f = 0; int64_t cv = 0;
                    if (da->a == x && da->b >= 0) { const_cache_lookup(cc, da->b, &f, &cv); if (f && cv == 1) match = 1; }
                    else if (da->b == x && da->a >= 0) { const_cache_lookup(cc, da->a, &f, &cv); if (f && cv == 1) match = 1; }
                    if (match && !val_safe_between(fn, udef, x, (size_t)udef[add_v], i))
                        match = 0;
                    new_op = (in.op == IR_LT || in.op == IR_GT) ? IR_EQ : IR_NE;
                }
            }
        }
        if (match) {
            int w = in.width;
            int64_t umax = (w == 8) ? (int64_t)(~(uint64_t)0) : (int64_t)((1ULL << (w * 8)) - 1ULL);
            IRValue c_max = fn->next_value_id++;
            if (fn->value_meta_cap > 0) {
                if (c_max >= fn->value_meta_cap) {
                    int nc = fn->value_meta_cap * 2;
                    while (nc <= c_max) nc *= 2;
                    if (fn->value_width) {
                        fn->value_width = xrealloc(fn->value_width, (size_t)nc * sizeof(int));
                        memset(fn->value_width + fn->value_meta_cap, 0, (size_t)(nc - fn->value_meta_cap) * sizeof(int));
                    }
                    if (fn->value_is_unsigned) {
                        fn->value_is_unsigned = xrealloc(fn->value_is_unsigned, (size_t)nc * sizeof(int));
                        memset(fn->value_is_unsigned + fn->value_meta_cap, 0, (size_t)(nc - fn->value_meta_cap) * sizeof(int));
                    }
                    if (fn->value_is_float) {
                        fn->value_is_float = xrealloc(fn->value_is_float, (size_t)nc * sizeof(int));
                        memset(fn->value_is_float + fn->value_meta_cap, 0, (size_t)(nc - fn->value_meta_cap) * sizeof(int));
                    }
                    fn->value_meta_cap = nc;
                }
                if (fn->value_width) fn->value_width[c_max] = w;
                if (fn->value_is_unsigned) fn->value_is_unsigned[c_max] = 1;
                if (fn->value_is_float) fn->value_is_float[c_max] = 0;
            }
            IRInst ci;
            memset(&ci, 0, sizeof(ci));
            ci.op = IR_CONST;
            ci.dst = c_max;
            ci.a = -1; ci.b = -1; ci.c = -1; ci.d = -1; ci.call_callee = -1;
            ci.imm = umax;
            ci.width = w;
            ci.is_unsigned = 1;
            ci.loc = in.loc;
            if (out.len + 2 > out.cap) {
                out.cap = out.cap * 2;
                out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
            }
            out.data[out.len++] = ci;
            in.op = new_op;
            in.a = x;
            in.b = c_max;
            out.data[out.len++] = in;
            changed = 1;
            continue;
        }
        if (out.len >= out.cap) {
            out.cap = out.cap * 2;
            out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
        }
        out.data[out.len++] = in;
    }
    if (changed) {
        free(fn->insts.data);
        fn->insts = out;
    } else {
        free(out.data);
    }
    return changed;
}

int scalar_peephole(IRFunction *fn) {
    int changed = 0;
    ConstCache cc;
    const_cache_build(&cc, fn);
    int *udef = peephole_o1_mode ? build_unique_def_map(fn) : NULL;
    if (peephole_o1_mode && udef) {
        if (peephole_uwrap_cmp(fn, &cc, udef)) {
            changed = 1;
            const_cache_invalidate();
            const_cache_build(&cc, fn);
            udef = build_unique_def_map(fn);
        }
        changed |= peephole_select_diff(fn, &cc, udef);
    }
    if (peephole_o1_mode) {
        /* Fold (-0.0) - C into the constant with its sign bit flipped.
         * Float negation is lowered as subtraction from -0.0, so a negated
         * literal otherwise stays a load plus subsd. */
        int nv = fn->next_value_id;
        /* Reusable scratch: scalar_peephole is not re-entered. */
        static int *g_ph_fdef;
        static int g_ph_fdef_cap;
        int fdef_need = nv > 0 ? nv : 1;
        if (fdef_need > g_ph_fdef_cap) {
            int nc = g_ph_fdef_cap ? g_ph_fdef_cap * 2 : 256;
            while (nc < fdef_need) nc *= 2;
            g_ph_fdef = xrealloc(g_ph_fdef, (size_t)nc * sizeof(int));
            g_ph_fdef_cap = nc;
        }
        int *fdef = g_ph_fdef;
        for (int v = 0; v < (nv > 0 ? nv : 1); v++) fdef[v] = -1;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *d = &fn->insts.data[i];
            if (d->dst >= 0 && d->dst < nv) {
                if (fdef[d->dst] == -1) fdef[d->dst] = (int)i;
                else fdef[d->dst] = -2;
            }
        }
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *inst = &fn->insts.data[i];
            if (inst->op != IR_FSUB) continue;
            if (!inst->is_float && !(inst->dst >= 0 && inst->dst < nv && fn->value_is_float && inst->dst < fn->value_meta_cap && fn->value_is_float[inst->dst])) continue;
            int w = inst->width ? inst->width : 8;
            if (w != 4 && w != 8) continue;
            if (inst->a < 0 || inst->a >= nv || inst->b < 0 || inst->b >= nv) continue;
            if (fdef[inst->a] < 0 || fdef[inst->b] < 0) continue;
            const IRInst *da = &fn->insts.data[fdef[inst->a]];
            const IRInst *db = &fn->insts.data[fdef[inst->b]];
            if (da->op != IR_CONST || !da->is_float) continue;
            if (db->op != IR_CONST || !db->is_float) continue;
            int64_t sign = (w == 4) ? (int64_t)0x80000000LL : (int64_t)0x8000000000000000LL;
            if (da->float_imm != sign) continue;
            inst->op = IR_CONST;
            inst->a = -1;
            inst->b = -1;
            inst->is_float = 1;
            inst->float_imm = db->float_imm ^ sign;
            changed = 1;
        }
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (peephole_o1_mode && peephole_select(fn, &cc, udef, inst)) {
            changed = 1;
            continue;
        }
        if (inst->op == IR_ADD || inst->op == IR_SUB || inst->op == IR_MUL ||
            inst->op == IR_BAND || inst->op == IR_BOR || inst->op == IR_BXOR ||
            inst->op == IR_DIV || inst->op == IR_MOD ||
            inst->op == IR_SHL || inst->op == IR_SHR) {
            if (inst->is_float) continue;
            int lf, rf;
            int64_t lv, rv;
            const_cache_lookup(&cc, inst->a, &lf, &lv);
            const_cache_lookup(&cc, inst->b, &rf, &rv);
            if (inst->a >= 0 && inst->a == inst->b) {
                if (inst->op == IR_SUB || inst->op == IR_BXOR) {
                    inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; continue;
                }
                if (peephole_o1_mode && (inst->op == IR_BAND || inst->op == IR_BOR)) {
                    inst->op = IR_COPY; inst->b = -1; changed = 1; continue;
                }
            }
            if (inst->op == IR_ADD) {
                if (lf && lv == 0) { inst->op = IR_COPY; inst->a = inst->b; inst->b = -1; changed = 1; }
                else if (rf && rv == 0) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (peephole_o1_mode && udef && ((rf && !lf) || (lf && !rf))) {
                    /* (x - C) + C -> x.  Two's complement, so the width wraps. */
                    IRValue xv = rf ? inst->a : inst->b;
                    int64_t c = rf ? rv : lv;
                    if (xv >= 0 && xv < fn->next_value_id && udef[xv] >= 0) {
                        const IRInst *s = &fn->insts.data[udef[xv]];
                        if (s->op == IR_SUB && !s->is_float && s->width == inst->width) {
                            int sl, sr; int64_t slv, srv;
                            const_cache_lookup(&cc, s->a, &sl, &slv);
                            const_cache_lookup(&cc, s->b, &sr, &srv);
                            if (sr && !sl && srv == c) {
                                inst->op = IR_COPY; inst->a = s->a; inst->b = -1; changed = 1;
                            }
                        }
                    }
                }
            } else if (inst->op == IR_SUB) {
                if (rf && rv == 0) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (lf && lv == 0) { inst->op = IR_NEG; inst->a = inst->b; inst->b = -1; changed = 1; }
                else if (peephole_o1_mode && udef && rf && !lf
                         && inst->a >= 0 && inst->a < fn->next_value_id && udef[inst->a] >= 0) {
                    /* (x + C) - C -> x. */
                    const IRInst *s = &fn->insts.data[udef[inst->a]];
                    if (s->op == IR_COPY && s->a >= 0 && s->a < fn->next_value_id
                        && udef[s->a] >= 0)
                        s = &fn->insts.data[udef[s->a]];
                    if (s->op == IR_ADD && !s->is_float && s->width == inst->width) {
                        int sl, sr; int64_t slv, srv;
                        const_cache_lookup(&cc, s->a, &sl, &slv);
                        const_cache_lookup(&cc, s->b, &sr, &srv);
                        IRValue base = -1;
                        int64_t ac = 0;
                        if (sr && !sl) { base = s->a; ac = srv; }
                        else if (sl && !sr) { base = s->b; ac = slv; }
                        if (base >= 0 && ac == rv) {
                            inst->op = IR_COPY; inst->a = base; inst->b = -1; changed = 1;
                        }
                    }
                }
            } else if (inst->op == IR_MUL) {
                if (lf && lv == 0) { inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; }
                else if (rf && rv == 0) { inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; }
                else if (lf && lv == 1) { inst->op = IR_COPY; inst->a = inst->b; inst->b = -1; changed = 1; }
                else if (rf && rv == 1) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (peephole_o1_mode && ((lf && lv == -1) || (rf && rv == -1))) {
                    inst->op = IR_NEG;
                    if (lf && lv == -1) inst->a = inst->b;
                    inst->b = -1;
                    changed = 1;
                }
            } else if (inst->op == IR_BAND) {
                if (lf && lv == 0) { inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; }
                else if (rf && rv == 0) { inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; }
                else if (peephole_o1_mode && udef && ((rf && !lf) || (lf && !rf))) {
                    /* shr of a zero-extended narrow load already clears the
                     * bits above the field.  AND with a mask that keeps all
                     * of those bits does nothing. */
                    IRValue sv0 = rf ? inst->a : inst->b;
                    int64_t sm = rf ? rv : lv;
                    int sw = inst->width ? inst->width : 4;
                    uint64_t sall = (sw >= 8) ? ~(uint64_t)0 : ((1ULL << (sw * 8)) - 1);
                    uint64_t srm = (uint64_t)sm & sall;
                    if (sv0 >= 0 && sv0 < fn->next_value_id && udef[sv0] >= 0) {
                        const IRInst *sh = &fn->insts.data[udef[sv0]];
                        for (int hop = 0; hop < 3 && (sh->op == IR_COPY || sh->op == IR_TRUNC)
                             && sh->a >= 0 && sh->a < fn->next_value_id && udef[sh->a] >= 0; hop++)
                            sh = &fn->insts.data[udef[sh->a]];
                        int sf = 0; int64_t ssh = 0;
                        if (sh->op == IR_SHR && !sh->is_float
                            && (const_cache_lookup(&cc, sh->b, &sf, &ssh), sf)
                            && ssh > 0 && ssh < 64
                            && sh->a >= 0 && sh->a < fn->next_value_id && udef[sh->a] >= 0) {
                            const IRInst *zx = &fn->insts.data[udef[sh->a]];
                            for (int hop = 0; hop < 2 && zx->op == IR_COPY && zx->a >= 0
                                 && zx->a < fn->next_value_id && udef[zx->a] >= 0; hop++)
                                zx = &fn->insts.data[udef[zx->a]];
                            int nbits = 0;
                            if (zx->op == IR_ZEXT && zx->imm > 0 && zx->imm <= 8)
                                nbits = (int)zx->imm * 8;
                            if (nbits > ssh) {
                                uint64_t keep = (1ULL << (nbits - (int)ssh)) - 1;
                                if ((~srm & keep) == 0) {
                                    inst->op = IR_COPY;
                                    inst->a = sv0;
                                    inst->b = -1;
                                    changed = 1;
                                }
                            }
                        }
                    }
                }
                if (inst->op == IR_BAND && peephole_o1_mode && udef && ((rf && !lf) || (lf && !rf))) {
                    /* (a & M1) ^ (b & M2) needs no further mask when every bit
                     * either operand can set is already inside the result mask. */
                    IRValue tv = rf ? inst->a : inst->b;
                    int64_t m = rf ? rv : lv;
                    int w = inst->width ? inst->width : 4;
                    uint64_t all1 = (w >= 8) ? ~(uint64_t)0 : ((1ULL << (w * 8)) - 1);
                    uint64_t rm = (uint64_t)m & all1;
                    if (tv >= 0 && tv < fn->next_value_id && udef[tv] >= 0) {
                        const IRInst *x = &fn->insts.data[udef[tv]];
                        for (int hop = 0; hop < 2 && x->op == IR_COPY && x->a >= 0
                             && x->a < fn->next_value_id && udef[x->a] >= 0; hop++)
                            x = &fn->insts.data[udef[x->a]];
                        if ((x->op == IR_BXOR || x->op == IR_BOR || x->op == IR_BAND)
                            && !x->is_float) {
                            uint64_t bits = 0;
                            int ok = 1;
                            IRValue sides[2] = { x->a, x->b };
                            for (int s = 0; s < 2 && ok; s++) {
                                IRValue sv = sides[s];
                                int sf = 0; int64_t svv = 0;
                                const_cache_lookup(&cc, sv, &sf, &svv);
                                if (sf) { bits |= (uint64_t)svv & all1; continue; }
                                if (sv < 0 || sv >= fn->next_value_id || udef[sv] < 0) {
                                    ok = 0; break;
                                }
                                const IRInst *bd = &fn->insts.data[udef[sv]];
                                int lim = (int)(all1 == ~(uint64_t)0 ? 64 : w * 8);
                                for (int hop = 0; hop < 4; hop++) {
                                    if (bd->op != IR_COPY && bd->op != IR_TRUNC
                                        && bd->op != IR_ZEXT)
                                        break;
                                    if (bd->op == IR_TRUNC && bd->width > 0 && bd->width < 8
                                        && bd->width * 8 < lim)
                                        lim = bd->width * 8;
                                    if (bd->a < 0 || bd->a >= fn->next_value_id
                                        || udef[bd->a] < 0)
                                        break;
                                    bd = &fn->insts.data[udef[bd->a]];
                                }
                                int bf = 0; int64_t bv = 0;
                                if (bd->op == IR_BAND && !bd->is_float) {
                                    const_cache_lookup(&cc, bd->b, &bf, &bv);
                                    if (!bf) const_cache_lookup(&cc, bd->a, &bf, &bv);
                                } else if (bd->op == IR_SHR && !bd->is_float && bd->a >= 0
                                           && bd->a < fn->next_value_id && udef[bd->a] >= 0) {
                                    int shf = 0; int64_t shv = 0;
                                    const_cache_lookup(&cc, bd->b, &shf, &shv);
                                    const IRInst *zx = &fn->insts.data[udef[bd->a]];
                                    if (shf && shv > 0 && shv < 64 && zx->op == IR_ZEXT
                                        && zx->imm > 0 && zx->imm * 8 > shv) {
                                        bf = 1;
                                        bv = (int64_t)((1ULL << ((int)zx->imm * 8 - (int)shv)) - 1);
                                    }
                                }
                                if (!bf) ok = 0;
                                else {
                                    uint64_t um = (uint64_t)bv & all1;
                                    if (lim < 64) um &= (1ULL << lim) - 1;
                                    bits |= um;
                                }
                            }
                            if (ok && (bits & ~rm) == 0) {
                                inst->op = IR_COPY;
                                inst->a = tv;
                                inst->b = -1;
                                changed = 1;
                            }
                        }
                    }
                }
                if (inst->op == IR_BAND && peephole_o1_mode && udef
                    && ((rf && !lf) || (lf && !rf))) {
                    IRValue tv = rf ? inst->a : inst->b;
                    int64_t m = rf ? rv : lv;
                    int w = inst->width ? inst->width : 4;
                    uint64_t all1 = (w >= 8) ? ~(uint64_t)0 : ((uint64_t)1 << (w * 8)) - 1;
                    uint64_t rm = (uint64_t)m & all1;
                    if ((scalar_possible_bits(fn, udef, &cc, tv, 0) & ~rm) == 0) {
                        inst->op = IR_COPY; inst->a = tv; inst->b = -1; changed = 1;
                    } else if (tv >= 0 && tv < fn->next_value_id && udef[tv] >= 0) {
                        const IRInst *d = &fn->insts.data[udef[tv]];
                        if ((d->op == IR_ZEXT || (d->op == IR_TRUNC && d->is_unsigned))
                            && !d->is_float) {
                            IRValue cur = tv;
                            IRValue peeled = -1;
                            for (int hop = 0; hop < 3 && cur >= 0
                                 && cur < fn->next_value_id && udef[cur] >= 0; hop++) {
                                const IRInst *cd = &fn->insts.data[udef[cur]];
                                if (cd->is_float) break;
                                if (cd->op == IR_COPY) {
                                    if (cd->a < 0 || cd->a >= fn->next_value_id
                                        || !val_safe_between(fn, udef, cd->a, (size_t)udef[cur], i))
                                        break;
                                    cur = cd->a;
                                    continue;
                                }
                                if (cd->op == IR_ZEXT || (cd->op == IR_TRUNC && cd->is_unsigned)) {
                                    int sw = (cd->op == IR_ZEXT) ? (int)cd->imm : cd->width;
                                    if (sw <= 0 || sw >= 8) break;
                                    uint64_t sm = ((uint64_t)1 << (sw * 8)) - 1;
                                    if ((rm & ~sm) != 0) break;
                                    if (cd->a < 0 || cd->a >= fn->next_value_id
                                        || udef[cd->a] < 0
                                        || !val_safe_between(fn, udef, cd->a, (size_t)udef[cur], i))
                                        break;
                                    cur = cd->a;
                                    int daw = (fn->value_width && cur < fn->value_meta_cap
                                               && fn->value_width[cur] > 0)
                                              ? fn->value_width[cur]
                                              : fn->insts.data[udef[cur]].width;
                                    if (daw == w) { peeled = cur; break; }
                                    continue;
                                }
                                break;
                            }
                            if (peeled >= 0) {
                                if (rf) inst->a = peeled; else inst->b = peeled;
                                changed = 1;
                            }
                        } else if ((d->op == IR_BOR || d->op == IR_BXOR)
                                   && !d->is_float && d->width == w) {
                            if ((scalar_possible_bits(fn, udef, &cc, d->b, 0) & rm) == 0
                                && d->a >= 0 && d->a < fn->next_value_id
                                && val_safe_between(fn, udef, d->a, (size_t)udef[tv], i)) {
                                if (rf) inst->a = d->a; else inst->b = d->a;
                                changed = 1;
                            } else if ((scalar_possible_bits(fn, udef, &cc, d->a, 0) & rm) == 0
                                       && d->b >= 0 && d->b < fn->next_value_id
                                       && val_safe_between(fn, udef, d->b, (size_t)udef[tv], i)) {
                                if (rf) inst->a = d->b; else inst->b = d->b;
                                changed = 1;
                            }
                        }
                    }
                }
                if (inst->op == IR_BAND && peephole_o1_mode) {
                    int w = inst->width ? inst->width : 4;
                    uint64_t all1 = (w >= 8) ? ~(uint64_t)0 : ((uint64_t)1 << (w * 8)) - 1;
                    if (lf && ((uint64_t)lv & all1) == all1) {
                        inst->op = IR_COPY; inst->a = inst->b; inst->b = -1; changed = 1;
                    } else if (rf && ((uint64_t)rv & all1) == all1) {
                        inst->op = IR_COPY; inst->b = -1; changed = 1;
                    }
                }
            } else if (inst->op == IR_BOR || inst->op == IR_BXOR) {
                if (lf && lv == 0) { inst->op = IR_COPY; inst->a = inst->b; inst->b = -1; changed = 1; }
                else if (rf && rv == 0) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (peephole_o1_mode && udef && (inst->width == 4 || inst->width == 8)
                         && inst->a >= 0 && inst->a < fn->next_value_id
                         && inst->b >= 0 && inst->b < fn->next_value_id) {
                    /* Rotate recognition: (x << k) | (x >>u (W-k)) and
                     * (x << k) ^ (x >>u (W-k)) -> IR_ROL(x, k) (disjoint bit
                     * ranges, so BOR and BXOR are identical). */
                    int w = inst->width;
                    int bits = w * 8;
                    IRValue sa = inst->a, sb = inst->b;
                    int da_i = udef[sa], db_i = udef[sb];
                    for (int hop = 0; hop < 3 && da_i >= 0; hop++) {
                        const IRInst *t = &fn->insts.data[da_i];
                        if (t->op == IR_COPY && t->a >= 0 && t->a < fn->next_value_id
                            && val_safe_between(fn, udef, t->a, (size_t)da_i, i)) {
                            sa = t->a; da_i = udef[sa]; continue;
                        }
                        break;
                    }
                    for (int hop = 0; hop < 3 && db_i >= 0; hop++) {
                        const IRInst *t = &fn->insts.data[db_i];
                        if (t->op == IR_COPY && t->a >= 0 && t->a < fn->next_value_id
                            && val_safe_between(fn, udef, t->a, (size_t)db_i, i)) {
                            sb = t->a; db_i = udef[sb]; continue;
                        }
                        break;
                    }
                    if (da_i >= 0 && db_i >= 0) {
                        const IRInst *da = &fn->insts.data[da_i];
                        const IRInst *db = &fn->insts.data[db_i];
                        const IRInst *shl_i = NULL, *shr_i = NULL;
                        int shl_pos = -1;
                        if (da->op == IR_SHL && db->op == IR_SHR) {
                            shl_i = da; shl_pos = da_i; shr_i = db;
                        } else if (db->op == IR_SHL && da->op == IR_SHR) {
                            shl_i = db; shl_pos = db_i; shr_i = da;
                        }
                        if (shl_i && shr_i && !shl_i->is_float && !shr_i->is_float
                            && shr_i->is_unsigned
                            && shl_i->width == w && shr_i->width == w
                            && shl_i->a >= 0 && shr_i->a >= 0) {
                            int lf2 = 0, rf2 = 0;
                            int64_t kl = 0, kr = 0;
                            const_cache_lookup(&cc, shl_i->b, &lf2, &kl);
                            const_cache_lookup(&cc, shr_i->b, &rf2, &kr);
                            if (lf2 && rf2 && kl > 0 && kl < bits && kr == bits - kl) {
                                IRValue xa = shl_i->a, xb = shr_i->a;
                                int xai = shl_pos;
                                for (int hop = 0; hop < 3 && xa >= 0 && xa < fn->next_value_id
                                     && udef[xa] >= 0; hop++) {
                                    const IRInst *t = &fn->insts.data[udef[xa]];
                                    if (t->op == IR_COPY && t->a >= 0 && t->a < fn->next_value_id
                                        && val_safe_between(fn, udef, t->a, (size_t)udef[xa], i)) {
                                        xai = udef[xa]; xa = t->a; continue;
                                    }
                                    break;
                                }
                                for (int hop = 0; hop < 3 && xb >= 0 && xb < fn->next_value_id
                                     && udef[xb] >= 0; hop++) {
                                    const IRInst *t = &fn->insts.data[udef[xb]];
                                    if (t->op == IR_COPY && t->a >= 0 && t->a < fn->next_value_id
                                        && val_safe_between(fn, udef, t->a, (size_t)udef[xb], i)) {
                                        xb = t->a; continue;
                                    }
                                    break;
                                }
                                if (xa == xb && xa >= 0 && xa < fn->next_value_id
                                    && val_safe_between(fn, udef, xa, (size_t)xai, i)
                                    && val_safe_between(fn, udef, shl_i->b, (size_t)shl_pos, i)) {
                                    inst->op = IR_ROL;
                                    inst->a = xa;
                                    inst->b = shl_i->b;
                                    inst->is_unsigned = 1;
                                    changed = 1;
                                }
                            }
                        }
                    }
                }
            } else if (peephole_o1_mode && (inst->op == IR_SHL || inst->op == IR_SHR)) {
                if (rf && rv == 0) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (inst->op == IR_SHR && rf && udef && rv > 0
                         && inst->a >= 0 && inst->a < fn->next_value_id && udef[inst->a] >= 0) {
                    /* A zero-extended value has high bits clear, so a shift by
                     * at least the source width is zero (logical or arithmetic). */
                    const IRInst *s = &fn->insts.data[udef[inst->a]];
                    for (int hop = 0; hop < 3 && s->op == IR_COPY && s->a >= 0
                         && s->a < fn->next_value_id && udef[s->a] >= 0; hop++)
                        s = &fn->insts.data[udef[s->a]];
                    if (s->op == IR_ZEXT && s->imm > 0 && s->imm <= 8
                        && rv >= (int64_t)s->imm * 8) {
                        inst->op = IR_CONST;
                        inst->a = -1;
                        inst->b = -1;
                        inst->imm = 0;
                        changed = 1;
                    } else if (inst->is_unsigned && rv > 0 && rv < 64
                               && s->op == IR_SHL && !s->is_float
                               && s->width == inst->width && s->a >= 0
                               && s->a < fn->next_value_id) {
                        /* (x << k) >>u k == x when the bits x << k discards
                         * are known zero; otherwise the later pack/extract
                         * folds never see the original shift pair. */
                        int lf2 = 0; int64_t lv2 = 0;
                        const_cache_lookup(&cc, s->b, &lf2, &lv2);
                        int sw = inst->width ? inst->width : 4;
                        int bits = sw * 8;
                        if (lf2 && lv2 == rv && rv < bits
                            && val_safe_between(fn, udef, s->a, (size_t)udef[inst->a], i)) {
                            uint64_t wmask = (bits >= 64) ? ~(uint64_t)0
                                                          : (((uint64_t)1 << bits) - 1);
                            uint64_t keep = ((uint64_t)1 << (bits - (int)rv)) - 1;
                            if ((scalar_possible_bits(fn, udef, &cc, s->a, 0) & wmask & ~keep) == 0) {
                                inst->op = IR_COPY;
                                inst->a = s->a;
                                inst->b = -1;
                                changed = 1;
                            }
                        }
                    } else if (inst->is_unsigned && rv < 64
                               && (s->op == IR_BOR || s->op == IR_BXOR)
                               && !s->is_float && s->width == inst->width) {
                        int sw = inst->width ? inst->width : 4;
                        uint64_t wmask = (sw >= 8) ? ~(uint64_t)0 : (((uint64_t)1 << (sw * 8)) - 1);
                        if (((scalar_possible_bits(fn, udef, &cc, s->b, 0) & wmask) >> rv) == 0
                            && s->a >= 0 && s->a < fn->next_value_id
                            && val_safe_between(fn, udef, s->a, (size_t)udef[inst->a], i)) {
                            inst->a = s->a;
                            changed = 1;
                        } else if (((scalar_possible_bits(fn, udef, &cc, s->a, 0) & wmask) >> rv) == 0
                                   && s->b >= 0 && s->b < fn->next_value_id
                                   && val_safe_between(fn, udef, s->b, (size_t)udef[inst->a], i)) {
                            inst->a = s->b;
                            changed = 1;
                        }
                    }
                }
            } else if (peephole_o1_mode && inst->op == IR_DIV) {
                if (rf && rv == 1) { inst->op = IR_COPY; inst->b = -1; changed = 1; }
                else if (rf && !inst->is_unsigned && rv == -1) { inst->op = IR_NEG; inst->b = -1; changed = 1; }
            } else if (peephole_o1_mode && inst->op == IR_MOD) {
                if (rf && rv == 1) { inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = 0; changed = 1; }
            }
        } else if (peephole_o1_mode && !inst->is_float
                   && (inst->op == IR_EQ || inst->op == IR_NE || inst->op == IR_LT
                       || inst->op == IR_LE || inst->op == IR_GT || inst->op == IR_GE)
                   && inst->a >= 0 && inst->a == inst->b) {
            int res = (inst->op == IR_EQ || inst->op == IR_LE || inst->op == IR_GE) ? 1 : 0;
            inst->op = IR_CONST; inst->a = -1; inst->b = -1; inst->imm = res;
            inst->width = 4; inst->is_unsigned = 0;
            changed = 1;
        } else if (peephole_o1_mode && inst->op == IR_SELECT) {
            int cf = 0; int64_t cv = 0;
            const_cache_lookup(&cc, inst->c, &cf, &cv);
            if (inst->a == inst->b) {
                inst->op = IR_COPY; inst->b = -1; inst->c = -1; changed = 1;
            } else if (cf) {
                inst->op = IR_COPY;
                inst->a = (cv != 0) ? inst->a : inst->b;
                inst->b = -1; inst->c = -1;
                changed = 1;
            }
        } else if (peephole_o1_mode && udef && inst->op == IR_BITCAST
                   && inst->a >= 0 && inst->a < fn->next_value_id
                   && udef[inst->a] >= 0) {
            const IRInst *bc = &fn->insts.data[udef[inst->a]];
            if (bc->op == IR_BITCAST && bc->width == inst->width
                && bc->a >= 0 && bc->a < fn->next_value_id
                && (fn->value_is_float ? fn->value_is_float[bc->a] : 0)
                   == (fn->value_is_float ? fn->value_is_float[inst->dst] : 0)
                && val_safe_between(fn, udef, bc->a, (size_t)udef[inst->a], i)) {
                inst->op = IR_COPY;
                inst->a = bc->a;
                inst->b = -1;
                changed = 1;
            }
        } else if (peephole_o1_mode && udef && !inst->is_float && inst->op == IR_TRUNC
                   && inst->width == 4 && inst->a >= 0 && inst->a < fn->next_value_id
                   && udef[inst->a] >= 0) {
            const IRInst *src = &fn->insts.data[udef[inst->a]];
            IRValue lo = -1, hi = -1;
            size_t lo_i = 0, hi_i = 0;
            if ((src->op == IR_ZEXT || src->op == IR_SEXT) && src->imm == 4
                && val_safe_between(fn, udef, src->a, (size_t)udef[inst->a], i)) {
                inst->op = IR_COPY;
                inst->a = src->a;
                inst->b = -1;
                changed = 1;
            } else if (match_pack32_pair(fn, udef, &cc, inst->a, &lo, &hi, &lo_i, &hi_i)
                       && val_safe_between(fn, udef, lo, lo_i, i)) {
                inst->op = IR_COPY;
                inst->a = lo;
                inst->b = -1;
                changed = 1;
            } else if (src->op == IR_SHR && !src->is_float && src->width == 8) {
                int sf; int64_t sv;
                const_cache_lookup(&cc, src->b, &sf, &sv);
                if (sf && sv == 32
                    && match_pack32_pair(fn, udef, &cc, src->a, &lo, &hi, &lo_i, &hi_i)
                    && val_safe_between(fn, udef, hi, hi_i, i)) {
                    inst->op = IR_COPY;
                    inst->a = hi;
                    inst->b = -1;
                    changed = 1;
                }
            }
        } else if (peephole_o1_mode && !inst->is_float
                   && (inst->op == IR_SEXT || inst->op == IR_ZEXT)
                   && inst->imm == inst->width && inst->a >= 0) {
            inst->op = IR_COPY;
            inst->b = -1;
            changed = 1;
        } else if (peephole_o1_mode && udef && !inst->is_float
                   && inst->op == IR_ZEXT && inst->imm > 0
                   && inst->imm < inst->width && inst->a >= 0
                   && inst->a < fn->next_value_id && udef[inst->a] >= 0) {
            const IRInst *tr = &fn->insts.data[udef[inst->a]];
            if (tr->op == IR_TRUNC && tr->is_unsigned && !tr->is_float
                && tr->width == (int)inst->imm && tr->a >= 0
                && tr->a < fn->next_value_id && udef[tr->a] >= 0
                && val_safe_between(fn, udef, tr->a, (size_t)udef[inst->a], i)) {
                int tw = (fn->value_width && tr->a < fn->value_meta_cap
                          && fn->value_width[tr->a] > 0)
                         ? fn->value_width[tr->a]
                         : fn->insts.data[udef[tr->a]].width;
                uint64_t sm = ((uint64_t)1 << ((int)inst->imm * 8)) - 1;
                if (tw == inst->width
                    && (scalar_possible_bits(fn, udef, &cc, tr->a, 0) & ~sm) == 0) {
                    inst->op = IR_COPY;
                    inst->a = tr->a;
                    inst->b = -1;
                    changed = 1;
                }
            }
        }
    }
    /* udef is reusable scratch */
    const_cache_free(&cc);
    return changed;
}

/* ================================================================== */
/* scalar_strength_reduce — replace pow2 mul / unsigned div / mod      */
/* ================================================================== */

static void ensure_value_meta_slot(IRFunction *fn, int v, int width, int is_unsigned, int is_float) {
    if (!fn || !fn->value_width) return;
    if (v >= fn->value_meta_cap) {
        int old_cap = fn->value_meta_cap;
        int grow = old_cap ? old_cap : 16;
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

static int scalar_strength_reduce(IRFunction *fn) {
    int changed = 0;
    ConstCache cc;
    const_cache_build(&cc, fn);
    int *udef = build_unique_def_map(fn);

    /* Quick scan: only rebuild instruction array if any rewrite applies. */
    int any = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->is_float) continue;
        if (in->op == IR_DIV || in->op == IR_MOD) {
            int rf; int64_t rv;
            const_cache_lookup(&cc, in->b, &rf, &rv);
            if (rf && in->is_unsigned && rv > 0) {
                int w = in->width ? in->width : 4;
                uint64_t ru = (uint64_t)trunc_to_width(rv, w, 1);
                int sh = exact_log2_u64(ru);
                if (sh > 0 && sh < w * 8) { any = 1; break; }
            }
        } else if (in->op == IR_MUL) {
            int lf, rf; int64_t lv, rv;
            const_cache_lookup(&cc, in->a, &lf, &lv);
            const_cache_lookup(&cc, in->b, &rf, &rv);
            int w = in->width ? in->width : 4;
            int64_t cv = rf ? rv : (lf ? lv : 0);
            if ((rf || lf) && cv > 8) {
                uint64_t cu = (uint64_t)trunc_to_width(cv, w, 1);
                int sh = exact_log2_u64(cu);
                if (sh >= 4 && sh < w * 8) { any = 1; break; }
            }
            if ((in->width == 4 || in->width == 8) && ((rf && !lf) || (lf && !rf))) {
                int64_t c2 = rf ? rv : lv;
                IRValue xv = rf ? in->a : in->b;
                if (c2 != 0 && c2 != 1 && xv >= 0 && xv < fn->next_value_id && udef[xv] >= 0) {
                    const IRInst *xi = &fn->insts.data[udef[xv]];
                    if (xi->op == IR_ADD && !xi->is_float && xi->width == in->width) {
                        int xlf, xrf; int64_t xlv, xrv;
                        const_cache_lookup(&cc, xi->a, &xlf, &xlv);
                        const_cache_lookup(&cc, xi->b, &xrf, &xrv);
                        if ((xrf && !xlf) || (xlf && !xrf)) {
                            IRValue bx = xrf ? xi->a : xi->b;
                            if (val_safe_between(fn, udef, bx, (size_t)udef[xv], i)) {
                                any = 1; break;
                            }
                        }
                    }
                }
            }
        } else if (in->op == IR_ADD && (in->width == 4 || in->width == 8)) {
            int lf, rf; int64_t lv, rv;
            const_cache_lookup(&cc, in->a, &lf, &lv);
            const_cache_lookup(&cc, in->b, &rf, &rv);
            if ((rf && !lf) || (lf && !rf)) {
                IRValue xv = rf ? in->a : in->b;
                if (xv >= 0 && xv < fn->next_value_id && udef[xv] >= 0) {
                    const IRInst *xi = &fn->insts.data[udef[xv]];
                    if (xi->op == IR_ADD && !xi->is_float && xi->width == in->width) {
                        int xlf, xrf; int64_t xlv, xrv;
                        const_cache_lookup(&cc, xi->a, &xlf, &xlv);
                        const_cache_lookup(&cc, xi->b, &xrf, &xrv);
                        if ((xrf && !xlf) || (xlf && !xrf)) {
                            IRValue bx = xrf ? xi->a : xi->b;
                            if (val_safe_between(fn, udef, bx, (size_t)udef[xv], i)) {
                                any = 1; break;
                            }
                        }
                    }
                }
            }
        }
    }
    if (!any) {
        /* udef is reusable scratch */
        const_cache_free(&cc);
        return 0;
    }

    IRInstArray out;
    out.cap = fn->insts.len + 16;
    out.len = 0;
    out.data = xmalloc(out.cap * sizeof(IRInst));

    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst in = fn->insts.data[i];
        if (!in.is_float && (in.op == IR_DIV || in.op == IR_MOD)) {
            int rf; int64_t rv;
            const_cache_lookup(&cc, in.b, &rf, &rv);
            if (rf && in.is_unsigned && rv > 0) {
                int w = in.width ? in.width : 4;
                uint64_t ru = (uint64_t)trunc_to_width(rv, w, 1);
                int sh = exact_log2_u64(ru);
                if (sh > 0 && sh < w * 8) {
                    IRValue cv = fn->next_value_id++;
                    ensure_value_meta_slot(fn, cv, w, 1, 0);
                    IRInst ci;
                    memset(&ci, 0, sizeof(ci));
                    ci.op = IR_CONST;
                    ci.dst = cv;
                    ci.a = -1; ci.b = -1; ci.c = -1; ci.d = -1;
                    ci.call_callee = -1;
                    ci.width = w;
                    ci.is_unsigned = 1;
                    ci.loc = in.loc;
                    if (in.op == IR_DIV) {
                        ci.imm = sh;
                        in.op = IR_SHR;
                        in.b = cv;
                    } else {
                        ci.imm = (int64_t)(ru - 1);
                        in.op = IR_BAND;
                        in.b = cv;
                    }
                    if (out.len + 2 > out.cap) {
                        out.cap = out.cap * 2 + 2;
                        out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                    }
                    out.data[out.len++] = ci;
                    out.data[out.len++] = in;
                    changed = 1;
                    continue;
                }
            }
        } else if (!in.is_float && in.op == IR_MUL) {
            int lf, rf; int64_t lv, rv;
            const_cache_lookup(&cc, in.a, &lf, &lv);
            const_cache_lookup(&cc, in.b, &rf, &rv);
            int w = in.width ? in.width : 4;
            int side = (rf && rv > 8) ? 1 : ((lf && lv > 8) ? 0 : -1);
            if (side >= 0) {
                uint64_t cu = (uint64_t)trunc_to_width(side ? rv : lv, w, 1);
                int sh = exact_log2_u64(cu);
                if (sh >= 4 && sh < w * 8) {
                    IRValue cv = fn->next_value_id++;
                    ensure_value_meta_slot(fn, cv, w, in.is_unsigned ? 1 : 0, 0);
                    IRInst ci;
                    memset(&ci, 0, sizeof(ci));
                    ci.op = IR_CONST;
                    ci.dst = cv;
                    ci.a = -1; ci.b = -1; ci.c = -1; ci.d = -1;
                    ci.call_callee = -1;
                    ci.width = w;
                    ci.is_unsigned = in.is_unsigned;
                    ci.imm = sh;
                    ci.loc = in.loc;
                    in.op = IR_SHL;
                    if (side == 0) in.a = in.b;
                    in.b = cv;
                    if (out.len + 2 > out.cap) {
                        out.cap = out.cap * 2 + 2;
                        out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                    }
                    out.data[out.len++] = ci;
                    out.data[out.len++] = in;
                    changed = 1;
                    continue;
                }
            }
            /* Distributive constant folding: (x + c1) * c2 -> x * c2 + (c1 * c2)
             * exposes CSE on x * c2 and lets subsequent + c3 fold with c1 * c2. */
            if ((in.width == 4 || in.width == 8) && ((rf && !lf) || (lf && !rf))) {
                IRValue xv = rf ? in.a : in.b;
                int64_t c2 = rf ? rv : lv;
                if (c2 != 0 && c2 != 1 && xv >= 0 && xv < fn->next_value_id && udef[xv] >= 0) {
                    const IRInst *xi = &fn->insts.data[udef[xv]];
                    if (xi->op == IR_ADD && !xi->is_float && xi->width == in.width) {
                        int xlf, xrf; int64_t xlv, xrv;
                        const_cache_lookup(&cc, xi->a, &xlf, &xlv);
                        const_cache_lookup(&cc, xi->b, &xrf, &xrv);
                        if ((xrf && !xlf) || (xlf && !xrf)) {
                            IRValue base = xrf ? xi->a : xi->b;
                            int64_t c1 = xrf ? xrv : xlv;
                            if (base >= 0 && base < fn->next_value_id
                                && val_safe_between(fn, udef, base, (size_t)udef[xv], i)) {
                                int64_t cprod = trunc_to_width((int64_t)((uint64_t)c1 * (uint64_t)c2), in.width, in.is_unsigned);
                                IRValue mv = fn->next_value_id++;
                                IRValue cv = fn->next_value_id++;
                                ensure_value_meta_slot(fn, mv, in.width, in.is_unsigned ? 1 : 0, 0);
                                ensure_value_meta_slot(fn, cv, in.width, in.is_unsigned ? 1 : 0, 0);
                                IRInst mi; memset(&mi, 0, sizeof(mi));
                                mi.op = IR_MUL; mi.dst = mv; mi.a = base; mi.b = rf ? in.b : in.a;
                                mi.c = -1; mi.d = -1; mi.call_callee = -1;
                                mi.width = in.width; mi.is_unsigned = in.is_unsigned; mi.loc = in.loc;
                                IRInst ci; memset(&ci, 0, sizeof(ci));
                                ci.op = IR_CONST; ci.dst = cv; ci.a = -1; ci.b = -1; ci.c = -1; ci.d = -1;
                                ci.call_callee = -1; ci.width = in.width; ci.is_unsigned = in.is_unsigned;
                                ci.imm = cprod; ci.loc = in.loc;
                                in.op = IR_ADD; in.a = mv; in.b = cv;
                                if (out.len + 3 > out.cap) {
                                    out.cap = out.cap * 2 + 4;
                                    out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                                }
                                out.data[out.len++] = mi;
                                out.data[out.len++] = ci;
                                out.data[out.len++] = in;
                                changed = 1;
                                continue;
                            }
                        }
                    }
                }
            }
        } else if (!in.is_float && in.op == IR_ADD && (in.width == 4 || in.width == 8)) {
            int lf, rf; int64_t lv, rv;
            const_cache_lookup(&cc, in.a, &lf, &lv);
            const_cache_lookup(&cc, in.b, &rf, &rv);
            if ((rf && !lf) || (lf && !rf)) {
                IRValue xv = rf ? in.a : in.b;
                int64_t c2 = rf ? rv : lv;
                if (xv >= 0 && xv < fn->next_value_id && udef[xv] >= 0) {
                    const IRInst *xi = &fn->insts.data[udef[xv]];
                    if (xi->op == IR_ADD && !xi->is_float && xi->width == in.width) {
                        int xlf, xrf; int64_t xlv, xrv;
                        const_cache_lookup(&cc, xi->a, &xlf, &xlv);
                        const_cache_lookup(&cc, xi->b, &xrf, &xrv);
                        if ((xrf && !xlf) || (xlf && !xrf)) {
                            IRValue bx = xrf ? xi->a : xi->b;
                            int64_t c1 = xrf ? xrv : xlv;
                            if (val_safe_between(fn, udef, bx, (size_t)udef[xv], i)) {
                                int w = in.width;
                                int uns = in.is_unsigned ? 1 : 0;
                                int64_t csum = trunc_to_width((int64_t)((uint64_t)c1 + (uint64_t)c2), w, uns);
                                IRValue cv = fn->next_value_id++;
                                ensure_value_meta_slot(fn, cv, w, uns, 0);
                                IRInst ci;
                                memset(&ci, 0, sizeof(ci));
                                ci.op = IR_CONST;
                                ci.dst = cv;
                                ci.a = -1; ci.b = -1; ci.c = -1; ci.d = -1;
                                ci.call_callee = -1;
                                ci.width = w;
                                ci.is_unsigned = uns;
                                ci.imm = csum;
                                ci.loc = in.loc;
                                in.a = bx;
                                in.b = cv;
                                if (out.len + 2 > out.cap) {
                                    out.cap = out.cap * 2 + 2;
                                    out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
                                }
                                out.data[out.len++] = ci;
                                out.data[out.len++] = in;
                                changed = 1;
                                continue;
                            }
                        }
                    }
                }
            }
        }
        if (out.len >= out.cap) {
            out.cap *= 2;
            out.data = xrealloc(out.data, out.cap * sizeof(IRInst));
        }
        out.data[out.len++] = in;
    }

    /* udef is reusable scratch */
    const_cache_free(&cc);
    if (changed) {
        free(fn->insts.data);
        fn->insts = out;
    } else {
        free(out.data);
    }
    return changed;
}

/* ================================================================== */
/* scalar_copyprop — copy propagation & trivial phi elimination        */
/* ================================================================== */

static int cp_op_vec_store(IROpcode op) {
    return (op >= IR_VADD && op <= IR_VDAXPY);
}

static int cp_meta_compat(const IRFunction *fn, IRValue d, IRValue s) {
    if (d < 0 || s < 0) return 0;
    if (fn->value_meta_cap <= 0) return 1;
    if (d >= fn->value_meta_cap || s >= fn->value_meta_cap) return 0;
    if (fn->value_is_float && fn->value_is_float[d] != fn->value_is_float[s])
        return 0;
    if (fn->value_width && fn->value_width[d] != fn->value_width[s])
        return 0;
    return 1;
}

static int cp_replace_inst_uses(IRInst *inst, IRValue from, IRValue to) {
    int ch = 0;
    if (inst->op == IR_LABEL || inst->op == IR_BR) return 0;
    if (inst->op == IR_DBG_VALUE) {
        if (inst->a == from) { inst->a = to; ch = 1; }
        return ch;
    }
    if (inst->op != IR_ADDR && inst->a == from) {
        inst->a = to;
        ch = 1;
    }
    if (inst->op != IR_CBR && inst->op != IR_CALL && inst->op != IR_ASM
        && inst->b == from) {
        inst->b = to;
        ch = 1;
    }
    if (cp_op_vec_store(inst->op) && inst->dst == from) {
        inst->dst = to;
        ch = 1;
    }
    if (inst->op == IR_RETURN || inst->op == IR_SELECT || inst->op == IR_VDDOT2) {
        if (inst->c == from) { inst->c = to; ch = 1; }
        if (inst->op == IR_RETURN && inst->d == from) { inst->d = to; ch = 1; }
    }
    if (inst->op == IR_CALL || inst->op == IR_ASM) {
        if (inst->op == IR_CALL && inst->call_callee == from) {
            inst->call_callee = to;
            ch = 1;
        }
        for (int k = 0; k < inst->call_nargs; k++) {
            if (inst->call_args[k] == from) {
                inst->call_args[k] = to;
                ch = 1;
            }
        }
    }
    return ch;
}

static int cp_inst_defines(const IRInst *inst, IRValue v) {
    if (inst->dst == v && !cp_op_vec_store(inst->op)) return 1;
    if (inst->op == IR_CALL) {
        if (inst->b == v || inst->c == v || inst->d == v) return 1;
    } else if (ir_op_with_overflow(inst->op)) {
        if (inst->c == v) return 1;
    }
    return 0;
}

int scalar_copyprop(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len == 0) return 0;
    int has_copy = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_COPY) { has_copy = 1; break; }
    }
    if (!has_copy) return 0;

    int changed = 0;
    static int     *g_cp_def_cnt;
    static char    *g_cp_is_alloca;
    static IRValue *g_cp_rep;
    static IRValue *g_cp_phi_src;
    static char    *g_cp_phi_bad;
    static int      g_cp_cap;
    if (nv > g_cp_cap) {
        int ncap = g_cp_cap ? g_cp_cap * 2 : 256;
        while (ncap < nv) ncap *= 2;
        g_cp_def_cnt   = xrealloc(g_cp_def_cnt, (size_t)ncap * sizeof(int));
        g_cp_is_alloca = xrealloc(g_cp_is_alloca, (size_t)ncap);
        g_cp_rep       = xrealloc(g_cp_rep, (size_t)ncap * sizeof(IRValue));
        g_cp_phi_src   = xrealloc(g_cp_phi_src, (size_t)ncap * sizeof(IRValue));
        g_cp_phi_bad   = xrealloc(g_cp_phi_bad, (size_t)ncap);
        g_cp_cap       = ncap;
    }
    int *def_cnt = g_cp_def_cnt;
    char *is_alloca = g_cp_is_alloca;
    memset(def_cnt, 0, (size_t)nv * sizeof(int));
    memset(is_alloca, 0, (size_t)nv);

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv)
            is_alloca[in->dst] = 1;
        if (in->dst >= 0 && in->dst < nv && !cp_op_vec_store(in->op))
            def_cnt[in->dst]++;
        if (in->op == IR_CALL) {
            if (in->b >= 0 && in->b < nv) def_cnt[in->b]++;
            if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
            if (in->d >= 0 && in->d < nv) def_cnt[in->d]++;
        } else if (ir_op_with_overflow(in->op)) {
            if (in->c >= 0 && in->c < nv) def_cnt[in->c]++;
        }
    }

    /* 1. Drop self-copies `v = COPY v` immediately. */
    {
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_COPY && in->dst >= 0 && in->dst == in->a) {
                if (in->dst < nv && def_cnt[in->dst] > 0) def_cnt[in->dst]--;
                changed = 1;
                continue;
            }
            if (w != i) fn->insts.data[w] = *in;
            w++;
        }
        fn->insts.len = w;
    }

    /* 2. Build global replacement map for:
     *    (a) single-def COPYs of single-def values (`d = COPY s`, def_cnt[s]==1)
     *    (b) trivial phis: multi-def values whose ONLY definitions are
     *        `p = COPY s` or `p = COPY p` for one single-def `s`. */
    IRValue *rep = g_cp_rep;
    IRValue *phi_src = g_cp_phi_src;
    char *phi_bad = g_cp_phi_bad;
    for (int v = 0; v < nv; v++) {
        rep[v] = -1;
        phi_src[v] = -1;
        phi_bad[v] = 0;
    }

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        int d = in->dst;
        if (d < 0 || d >= nv || cp_op_vec_store(in->op)) continue;
        if (in->op == IR_COPY && in->a >= 0 && in->a < nv) {
            if (def_cnt[d] == 1 && def_cnt[in->a] == 1
                && !is_alloca[in->a] && d != fn->sret_value
                && cp_meta_compat(fn, d, in->a)) {
                rep[d] = in->a;
            } else if (def_cnt[d] > 1 && d != fn->sret_value) {
                if (in->a != d) {
                    if (phi_src[d] == -1) phi_src[d] = in->a;
                    else if (phi_src[d] != in->a) phi_bad[d] = 1;
                }
            }
        } else {
            if (def_cnt[d] > 1) phi_bad[d] = 1;
        }
    }

    for (int v = 0; v < nv; v++) {
        if (def_cnt[v] > 1 && !phi_bad[v] && phi_src[v] >= 0
            && phi_src[v] < nv && def_cnt[phi_src[v]] == 1
            && !is_alloca[phi_src[v]] && cp_meta_compat(fn, v, phi_src[v])) {
            rep[v] = phi_src[v];
        }
    }


    /* Path-compress rep[] chains (avoiding any cycles). */
    for (int v = 0; v < nv; v++) {
        if (rep[v] < 0) continue;
        IRValue cur = rep[v];
        int steps = 0;
        while (cur >= 0 && cur < nv && rep[cur] >= 0 && rep[cur] != v && steps++ < 64)
            cur = rep[cur];
        if (cur == v) rep[v] = -1;
        else rep[v] = cur;
    }

    /* Apply global replacements across all instructions. */
    int any_global = 0;
    for (int v = 0; v < nv; v++) if (rep[v] >= 0) { any_global = 1; break; }
    if (any_global) {
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_LABEL || in->op == IR_BR) continue;
            if (in->op == IR_DBG_VALUE) {
                if (in->a >= 0 && in->a < nv && rep[in->a] >= 0)
                    in->a = rep[in->a];
                continue;
            }
            if (in->op != IR_ADDR && in->a >= 0 && in->a < nv && rep[in->a] >= 0) {
                in->a = rep[in->a];
                changed = 1;
            }
            if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
                && in->b >= 0 && in->b < nv && rep[in->b] >= 0) {
                in->b = rep[in->b];
                changed = 1;
            }
            if (cp_op_vec_store(in->op) && in->dst >= 0 && in->dst < nv
                && rep[in->dst] >= 0) {
                in->dst = rep[in->dst];
                changed = 1;
            }
            if (in->op == IR_RETURN || in->op == IR_SELECT || in->op == IR_VDDOT2) {
                if (in->c >= 0 && in->c < nv && rep[in->c] >= 0) { in->c = rep[in->c]; changed = 1; }
                if (in->op == IR_RETURN && in->d >= 0 && in->d < nv && rep[in->d] >= 0) { in->d = rep[in->d]; changed = 1; }
            }
            if (in->op == IR_CALL || in->op == IR_ASM) {
                if (in->op == IR_CALL && in->call_callee >= 0
                    && in->call_callee < nv && rep[in->call_callee] >= 0) {
                    in->call_callee = rep[in->call_callee];
                    changed = 1;
                }
                for (int k = 0; k < in->call_nargs; k++) {
                    IRValue av = in->call_args[k];
                    if (av >= 0 && av < nv && rep[av] >= 0) {
                        in->call_args[k] = rep[av];
                        changed = 1;
                    }
                }
            }
        }
        /* Remove now-redundant copies whose dst was replaced (for trivial phis
         * too, since DCE doesn't remove multi-def COPYs if another copy reads
         * it; any remaining dead single-def copy is removed by DCE or here). */
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_COPY && in->dst >= 0 && in->dst < nv && rep[in->dst] >= 0) {
                changed = 1;
                continue;
            }
            if (w != i) fn->insts.data[w] = *in;
            w++;
        }
        fn->insts.len = w;
    }


    /* 3. Local (same-block) propagation for single-def COPYs of multi-def
     *    values (e.g. `v_tmp = COPY phi_i` from mem2reg IR_LOAD).
     *    Safe up to the first instruction in the block that redefines `src`.
     *    If all uses of `d` are in that safe window, `d` becomes dead and DCE
     *    eliminates the COPY completely! */
    size_t bpos = 0, bstart = 0, bend = 0;
    while (scalar_next_block(&fn->insts, &bpos, &bstart, &bend)) {
        for (size_t i = bstart; i < bend; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op != IR_COPY) continue;
            IRValue d = in->dst;
            IRValue s = in->a;
            if (d < 0 || d >= nv || s < 0 || s >= nv || d == s) continue;
            if (def_cnt[d] != 1 || def_cnt[s] <= 1) continue;
            if (is_alloca[s] || d == fn->sret_value) continue;
            if (!cp_meta_compat(fn, d, s)) continue;

            for (size_t j = i + 1; j < bend; j++) {
                IRInst *u = &fn->insts.data[j];
                /* Replace uses in instruction j BEFORE checking if j redefines s
                 * (e.g. `phi_i = COPY v_tmp` reads v_tmp before writing phi_i). */
                if (cp_replace_inst_uses(u, d, s))
                    changed = 1;
                if (cp_inst_defines(u, s))
                    break;
            }
        }
    }


    return changed;
}

/* ================================================================== */
/* scalar_cfg_simplify — constant branches & unreachable blocks        */
/* ================================================================== */

int scalar_cfg_simplify(IRFunction *fn) {
    if (fn->insts.len == 0) return 0;
    int has_cbr = 0, has_br = 0, has_lbl = 0, has_cgoto = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_CBR) has_cbr = 1;
        else if (op == IR_BR) has_br = 1;
        else if (op == IR_LABEL) has_lbl = 1;
        else if (op == IR_LADDR || op == IR_JMP_PTR) has_cgoto = 1;
    }
    if (!has_cbr && !has_br && !has_lbl) return 0;
    int changed = 0;

    /* 1. Constant-condition CBR -> BR, and degenerate CBR (t == f) -> BR. */
    if (has_cbr) {
        ConstCache cc;
        const_cache_build(&cc, fn);
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op != IR_CBR) continue;
            if (in->imm == in->b) {
                in->op = IR_BR;
                in->a = -1;
                in->b = -1;
                changed = 1;
                has_br = 1;
                continue;
            }
            int f; int64_t v;
            const_cache_lookup(&cc, in->a, &f, &v);
            if (!f && in->a >= 0) {
                /* Also check same-block def of multi-def boolean phis (from
                 * short-circuit &&/|| after Step 4b drops the join label). */
                int steps = 0;
                for (size_t k = i; k > 0 && steps < 8; k--) {
                    const IRInst *p = &fn->insts.data[k - 1];
                    if (p->op == IR_DBG_VALUE) continue;
                    steps++;
                    if (p->op == IR_LABEL || p->op == IR_BR || p->op == IR_CBR
                        || p->op == IR_BR_TABLE || p->op == IR_JMP_PTR
                        || p->op == IR_RETURN)
                        break;
                    if (p->dst == in->a) {
                        if (p->op == IR_CONST && !p->is_float) {
                            f = 1; v = p->imm;
                        } else if (p->op == IR_COPY) {
                            const_cache_lookup(&cc, p->a, &f, &v);
                        }
                        break;
                    }
                }
            }
            if (f) {
                int64_t target = (v != 0) ? in->imm : in->b;
                in->op = IR_BR;
                in->a = -1;
                in->b = -1;
                in->imm = target;
                changed = 1;
                has_br = 1;
            }
        }
        const_cache_free(&cc);
    }

    /* 2. Remove fallthrough `BR L` immediately followed by `LABEL L`. */
    if (has_br && has_lbl) {
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op == IR_BR) {
                size_t j = i + 1;
                while (j < fn->insts.len && fn->insts.data[j].op == IR_DBG_VALUE)
                    j++;
                if (j < fn->insts.len && fn->insts.data[j].op == IR_LABEL
                    && fn->insts.data[j].imm == in->imm) {
                    changed = 1;
                    continue;
                }
            }
            if (w != i) fn->insts.data[w] = *in;
            w++;
        }
        fn->insts.len = w;
    }

    /* 3. Remove unreachable blocks (skip if function uses computed goto). */
    if (!has_cgoto) {
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        if (cfg.num > 1) {
            static char  *g_cs_reach;
            static int   *g_cs_stk;
            static size_t g_cs_blk_cap;
            if (cfg.num > g_cs_blk_cap) {
                size_t nc = g_cs_blk_cap ? g_cs_blk_cap * 2 : 128;
                while (nc < cfg.num) nc *= 2;
                g_cs_reach = xrealloc(g_cs_reach, nc);
                g_cs_stk   = xrealloc(g_cs_stk, nc * sizeof(int));
                g_cs_blk_cap = nc;
            }
            char *reach = g_cs_reach;
            memset(reach, 0, cfg.num);
            int *stk = g_cs_stk;
            size_t sp = 0;
            reach[cfg.entry] = 1;
            stk[sp++] = cfg.entry;
            while (sp > 0) {
                int b = stk[--sp];
                const CFGBlock *blk = &cfg.blocks[b];
                for (size_t si = 0; si < blk->num_succs; si++) {
                    int s = blk->succs[si];
                    if (s >= 0 && (size_t)s < cfg.num && !reach[s]) {
                        reach[s] = 1;
                        stk[sp++] = s;
                    }
                }
            }
            int any_dead = 0;
            for (size_t bi = 0; bi < cfg.num; bi++) {
                if (!reach[bi] && cfg.blocks[bi].end > cfg.blocks[bi].start) {
                    any_dead = 1;
                    break;
                }
            }
            if (any_dead) {
                IRInstArray out;
                out.cap = fn->insts.len;
                out.len = 0;
                out.data = xmalloc((out.cap ? out.cap : 1) * sizeof(IRInst));
                /* Keep leading IR_PARAMs at index 0 (backends expect them
                 * first), then preserve IR_ALLOCAs from unreachable blocks so
                 * a goto into a dead-by-fallthrough block still has its slot. */
                size_t entry_start = cfg.blocks[cfg.entry].start;
                size_t entry_end = cfg.blocks[cfg.entry].end;
                size_t param_end = entry_start;
                while (param_end < entry_end
                       && fn->insts.data[param_end].op == IR_PARAM) {
                    out.data[out.len++] = fn->insts.data[param_end++];
                }
                for (size_t bi = 0; bi < cfg.num; bi++) {
                    if (reach[bi]) continue;
                    for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++) {
                        if (fn->insts.data[ii].op == IR_ALLOCA)
                            out.data[out.len++] = fn->insts.data[ii];
                    }
                }
                for (size_t bi = 0; bi < cfg.num; bi++) {
                    if (!reach[bi]) continue;
                    size_t st = (bi == (size_t)cfg.entry) ? param_end : cfg.blocks[bi].start;
                    for (size_t ii = st; ii < cfg.blocks[bi].end; ii++)
                        out.data[out.len++] = fn->insts.data[ii];
                }
                free(fn->insts.data);
                fn->insts = out;
                changed = 1;
            }
        }
        cfg_free(&cfg);

        /* 4. Jump-to-jump threading (LABEL L1; BR L2 -> redirect L1 to L2)
         *    and removal of unreferenced IR_LABELs (merges consecutive blocks
         *    after inlining so local CSE and load/store forwarding see one block). */
        int max_lbl = fn->next_label_id;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if ((in->op == IR_LABEL || in->op == IR_BR) && in->imm >= max_lbl)
                max_lbl = (int)in->imm + 1;
            if (in->op == IR_CBR) {
                if (in->imm >= max_lbl) max_lbl = (int)in->imm + 1;
                if (in->b >= max_lbl) max_lbl = in->b + 1;
            }
            if (in->op == IR_BR_TABLE) {
                if (in->imm >= max_lbl) max_lbl = (int)in->imm + 1;
                for (int k = 0; k < in->call_nargs; k++)
                    if (in->call_args[k] >= max_lbl) max_lbl = in->call_args[k] + 1;
            }
        }
        if (max_lbl > 0) {
            static int     *g_cs_fwd;
            static IRValue *g_cs_cbr_v;
            static int     *g_cs_cbr_t;
            static int     *g_cs_cbr_f;
            static char    *g_cs_lbl_used;
            static int      g_cs_lbl_cap;
            if (max_lbl > g_cs_lbl_cap) {
                int nc = g_cs_lbl_cap ? g_cs_lbl_cap * 2 : 128;
                while (nc < max_lbl) nc *= 2;
                g_cs_fwd      = xrealloc(g_cs_fwd, (size_t)nc * sizeof(int));
                g_cs_cbr_v    = xrealloc(g_cs_cbr_v, (size_t)nc * sizeof(IRValue));
                g_cs_cbr_t    = xrealloc(g_cs_cbr_t, (size_t)nc * sizeof(int));
                g_cs_cbr_f    = xrealloc(g_cs_cbr_f, (size_t)nc * sizeof(int));
                g_cs_lbl_used = xrealloc(g_cs_lbl_used, (size_t)nc);
                g_cs_lbl_cap  = nc;
            }
            int *fwd = g_cs_fwd;
            memset(fwd, -1, (size_t)max_lbl * sizeof(int));
            for (size_t i = 0; i < fn->insts.len; i++) {
                if (fn->insts.data[i].op != IR_LABEL) continue;
                size_t j = i + 1;
                while (j < fn->insts.len && fn->insts.data[j].op == IR_DBG_VALUE)
                    j++;
                if (j < fn->insts.len && fn->insts.data[j].op == IR_BR) {
                    int l1 = (int)fn->insts.data[i].imm;
                    int l2 = (int)fn->insts.data[j].imm;
                    if (l1 >= 0 && l1 < max_lbl && l2 >= 0 && l2 < max_lbl && l1 != l2)
                        fwd[l1] = l2;
                }
            }
            /* Never thread into a loop header: an empty arm that jumps
             * straight to the header test re-evaluates the condition
             * with unchanged operands (self-loop when codegen lands the
             * header label on the test after fused-skipping the header's
             * leading computations).  Classic join targets still thread. */
            {
                int any_fwd = 0;
                for (int l = 0; l < max_lbl; l++)
                    if (fwd[l] >= 0) any_fwd = 1;
                if (any_fwd) {
                    CFG hcfg;
                    cfg_build(&hcfg, &fn->insts);
                    DomTree hdt;
                    domtree_build_idom(&hdt, &hcfg);
                    static char *g_ishdr_buf;
                    static int g_ishdr_cap;
                    if (max_lbl > g_ishdr_cap) {
                        int nc = g_ishdr_cap ? g_ishdr_cap * 2 : 64;
                        while (nc < max_lbl) nc *= 2;
                        g_ishdr_buf = xrealloc(g_ishdr_buf, (size_t)nc);
                        g_ishdr_cap = nc;
                    }
                    char *is_hdr = g_ishdr_buf;
                    memset(is_hdr, 0, (size_t)max_lbl);
                    for (size_t b = 0; b < hcfg.num; b++) {
                        int lbl = hcfg.blocks[b].label;
                        if (lbl < 0 || lbl >= max_lbl) continue;
                        for (size_t pi = 0; pi < hcfg.blocks[b].num_preds; pi++) {
                            int p = hcfg.blocks[b].preds[pi];
                            if (p >= 0 && p != (int)b
                                && domtree_dominates(&hdt, (int)b, p))
                                is_hdr[lbl] = 1;
                        }
                    }
                    for (int l = 0; l < max_lbl; l++)
                        if (fwd[l] >= 0 && is_hdr[fwd[l]]) fwd[l] = -1;
                    domtree_free(&hdt);
                    cfg_free(&hcfg);
                }
            }
            for (int l = 0; l < max_lbl; l++) {
                if (fwd[l] < 0) continue;
                int cur = fwd[l], steps = 0;
                while (cur >= 0 && cur < max_lbl && fwd[cur] >= 0 && fwd[cur] != l && steps++ < 32)
                    cur = fwd[cur];
                if (cur != l) fwd[l] = cur;
                else fwd[l] = -1;
            }
            for (size_t i = 0; i < fn->insts.len; i++) {
                IRInst *in = &fn->insts.data[i];
                if (in->op == IR_BR && in->imm >= 0 && in->imm < max_lbl && fwd[in->imm] >= 0) {
                    in->imm = fwd[in->imm]; changed = 1;
                } else if (in->op == IR_CBR) {
                    if (in->imm >= 0 && in->imm < max_lbl && fwd[in->imm] >= 0) {
                        in->imm = fwd[in->imm]; changed = 1;
                    }
                    if (in->b >= 0 && in->b < max_lbl && fwd[in->b] >= 0) {
                        in->b = fwd[in->b]; changed = 1;
                    }
                } else if (in->op == IR_BR_TABLE) {
                    if (in->imm >= 0 && in->imm < max_lbl && fwd[in->imm] >= 0) {
                        in->imm = fwd[in->imm]; changed = 1;
                    }
                    for (int k = 0; k < in->call_nargs; k++) {
                        int t = in->call_args[k];
                        if (t >= 0 && t < max_lbl && fwd[t] >= 0) {
                            in->call_args[k] = fwd[t]; changed = 1;
                        }
                    }
                }
            }
            /* 4b. Boolean-phi-to-CBR jump threading: if L_join is a bare
             * `LABEL L_join; CBR(v, L_t, L_f)` and a predecessor sets
             * `v = COPY const` (or `v = CONST`) before `BR L_join`, redirect
             * the BR straight to L_t or L_f.  Eliminates short-circuit &&/||
             * materialization (mov $1; jmp; mov $0; test; je). */
            if (!has_cgoto) {
                IRValue *cbr_v = g_cs_cbr_v;
                int *cbr_t = g_cs_cbr_t;
                int *cbr_f = g_cs_cbr_f;
                memset(cbr_v, -1, (size_t)max_lbl * sizeof(IRValue));
                int any_cbr = 0;
                for (size_t i = 0; i < fn->insts.len; i++) {
                    if (fn->insts.data[i].op != IR_LABEL) continue;
                    size_t j = i + 1;
                    while (j < fn->insts.len && fn->insts.data[j].op == IR_DBG_VALUE)
                        j++;
                    if (j < fn->insts.len && fn->insts.data[j].op == IR_CBR) {
                        int l = (int)fn->insts.data[i].imm;
                        const IRInst *cb = &fn->insts.data[j];
                        if (l >= 0 && l < max_lbl && cb->a >= 0
                            && cb->imm >= 0 && cb->imm < max_lbl
                            && cb->b >= 0 && cb->b < max_lbl
                            && cb->imm != l && cb->b != l) {
                            cbr_v[l] = cb->a;
                            cbr_t[l] = (int)cb->imm;
                            cbr_f[l] = cb->b;
                            any_cbr = 1;
                        }
                    }
                }
                if (any_cbr) {
                    ConstCache cc2;
                    const_cache_build(&cc2, fn);
                    for (size_t i = 0; i < fn->insts.len; i++) {
                        IRInst *br = &fn->insts.data[i];
                        if (br->op != IR_BR || br->imm < 0 || br->imm >= max_lbl)
                            continue;
                        IRValue cv = cbr_v[br->imm];
                        if (cv < 0) continue;
                        /* Scan back in the same block for the latest def of cv. */
                        int found = 0;
                        int64_t kval = 0;
                        int steps = 0;
                        for (size_t k = i; k > 0 && steps < 8; k--) {
                            const IRInst *p = &fn->insts.data[k - 1];
                            if (p->op == IR_DBG_VALUE) continue;
                            steps++;
                            if (p->op == IR_LABEL || p->op == IR_BR
                                || p->op == IR_CBR || p->op == IR_BR_TABLE
                                || p->op == IR_JMP_PTR || p->op == IR_RETURN)
                                break;
                            if (p->dst == cv) {
                                if (p->op == IR_CONST && !p->is_float) {
                                    found = 1; kval = p->imm;
                                } else if (p->op == IR_COPY) {
                                    const_cache_lookup(&cc2, p->a, &found, &kval);
                                }
                                break;
                            }
                        }
                        if (found) {
                            br->imm = (kval != 0) ? cbr_t[br->imm] : cbr_f[br->imm];
                            changed = 1;
                        }
                    }
                    const_cache_free(&cc2);
                }
            }

            /* Drop unreferenced IR_LABELs so straight-line blocks merge. */
            char *lbl_used = g_cs_lbl_used;
            memset(lbl_used, 0, (size_t)max_lbl);
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op == IR_BR && in->imm >= 0 && in->imm < max_lbl)
                    lbl_used[in->imm] = 1;
                else if (in->op == IR_CBR) {
                    if (in->imm >= 0 && in->imm < max_lbl) lbl_used[in->imm] = 1;
                    if (in->b >= 0 && in->b < max_lbl) lbl_used[in->b] = 1;
                } else if (in->op == IR_BR_TABLE) {
                    if (in->imm >= 0 && in->imm < max_lbl) lbl_used[in->imm] = 1;
                    for (int k = 0; k < in->call_nargs; k++) {
                        int t = in->call_args[k];
                        if (t >= 0 && t < max_lbl) lbl_used[t] = 1;
                    }
                }
            }
            size_t w = 0;
            for (size_t i = 0; i < fn->insts.len; i++) {
                const IRInst *in = &fn->insts.data[i];
                if (in->op == IR_LABEL && in->imm >= 0 && in->imm < max_lbl
                    && !lbl_used[in->imm]) {
                    changed = 1;
                    continue;
                }
                if (w != i) fn->insts.data[w] = fn->insts.data[i];
                w++;
            }
            fn->insts.len = w;
        }

        /* 5. Single-predecessor block merging (-O1): if b1 ends with IR_BR L2
         *    and target b2 (b2 != b1, b2 != entry) has sole predecessor b1 and
         *    an explicit terminator, splice b2 onto b1 so copy/forwprop can
         *    fold across the eliminated jump. */
        if (peephole_o1_mode && fn->insts.len > 0) {
            CFG mcfg;
            cfg_build(&mcfg, &fn->insts);
            int mb1 = -1, mb2 = -1;
            for (size_t b1 = 0; b1 < mcfg.num && mb1 < 0; b1++) {
                if (mcfg.blocks[b1].end <= mcfg.blocks[b1].start) continue;
                const IRInst *last1 = &fn->insts.data[mcfg.blocks[b1].end - 1];
                if (last1->op != IR_BR || mcfg.blocks[b1].num_succs != 1) continue;
                int b2 = mcfg.blocks[b1].succs[0];
                /* Require b2 > b1 so splicing b2 onto b1 never moves b2's
                 * definitions after blocks that dominate-use them in linear
                 * IR order. */
                if (b2 <= (int)b1 || (size_t)b2 >= mcfg.num
                    || b2 == mcfg.entry)
                    continue;
                if (mcfg.blocks[b2].num_preds != 1
                    || mcfg.blocks[b2].preds[0] != (int)b1)
                    continue;
                if (mcfg.blocks[b2].label != (int)last1->imm) continue;
                int addr_taken = 0;
                for (size_t li = 0; li < fn->insts.len; li++) {
                    if (fn->insts.data[li].op == IR_LADDR
                        && fn->insts.data[li].imm == mcfg.blocks[b2].label) {
                        addr_taken = 1;
                        break;
                    }
                }
                if (addr_taken) continue;
                if (mcfg.blocks[b2].end <= mcfg.blocks[b2].start) continue;
                IROpcode op2 = fn->insts.data[mcfg.blocks[b2].end - 1].op;
                if (op2 != IR_BR && op2 != IR_CBR && op2 != IR_RETURN
                    && op2 != IR_BR_TABLE && op2 != IR_JMP_PTR)
                    continue;
                mb1 = (int)b1;
                mb2 = b2;
            }
            if (mb1 >= 0 && mb2 >= 0) {
                IRInstArray out;
                out.cap = fn->insts.len;
                out.len = 0;
                out.data = xmalloc((out.cap ? out.cap : 1) * sizeof(IRInst));
                for (size_t bi = 0; bi < mcfg.num; bi++) {
                    if ((int)bi == mb2) continue;
                    size_t st = mcfg.blocks[bi].start;
                    size_t en = mcfg.blocks[bi].end;
                    if ((int)bi == mb1) {
                        for (size_t ii = st; ii + 1 < en; ii++)
                            out.data[out.len++] = fn->insts.data[ii];
                        size_t s2 = mcfg.blocks[mb2].start;
                        size_t e2 = mcfg.blocks[mb2].end;
                        if (s2 < e2 && fn->insts.data[s2].op == IR_LABEL)
                            s2++;
                        for (size_t ii = s2; ii < e2; ii++)
                            out.data[out.len++] = fn->insts.data[ii];
                    } else {
                        for (size_t ii = st; ii < en; ii++)
                            out.data[out.len++] = fn->insts.data[ii];
                    }
                }
                free(fn->insts.data);
                fn->insts = out;
                changed = 1;
            }
            cfg_free(&mcfg);
        }
    }

    return changed;
}

/* ================================================================== */
/* scalar_renumber — compact value ids to tighten the stack frame      */
/* ================================================================== */

void scalar_renumber(IRFunction *fn) {
    int max_vid = fn->next_value_id;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *inst = &fn->insts.data[i];
        if (inst->dst >= max_vid) max_vid = inst->dst + 1;
        if (inst->a >= max_vid) max_vid = inst->a + 1;
        if (inst->op != IR_CBR && inst->b >= max_vid) max_vid = inst->b + 1;
        if ((inst->op == IR_CALL || inst->op == IR_RETURN
             || inst->op == IR_SELECT || inst->op == IR_VDDOT2 || ir_op_with_overflow(inst->op)) && inst->c >= 0) {
            if (inst->c >= max_vid) max_vid = inst->c + 1;
            if (inst->op != IR_SELECT && inst->op != IR_VDDOT2 && inst->d >= max_vid) max_vid = inst->d + 1;
        }
        if (inst->op == IR_CALL || inst->op == IR_ASM) {
            if (inst->call_callee >= max_vid) max_vid = inst->call_callee + 1;
            for (int k = 0; k < inst->call_nargs; k++) {
                if (k < IR_CALL_MAX_ARGS && inst->call_args[k] >= max_vid)
                    max_vid = inst->call_args[k] + 1;
            }
        }
    }
    if (max_vid <= 0) return;
    static int *g_ren_map;
    static int  g_ren_cap;
    if (max_vid > g_ren_cap) {
        int ncap = g_ren_cap ? g_ren_cap * 2 : 256;
        while (ncap < max_vid) ncap *= 2;
        g_ren_map = xrealloc(g_ren_map, (size_t)ncap * sizeof(int));
        g_ren_cap = ncap;
    }
    int *map = g_ren_map;
    for (int i = 0; i < max_vid; i++) map[i] = -1;

    /* Assign new ids in first-seen order.
     * Note: IR_CBR's `b` field is a label id (not a value); IR_LABEL/IR_BR
     * carry no value operands.  IR_CALL has additional value uses in
     * call_args (and IR_ASM operands).  Skip label fields when walking. */
    int next = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_LABEL || inst->op == IR_BR) continue;
        /* Debug markers observe ids, they never introduce them: giving one a
         * fresh id would inflate the frame and change codegen under -g. */
        if (inst->op == IR_DBG_VALUE) continue;
        if (inst->dst >= 0 && inst->dst < max_vid && map[inst->dst] == -1)
            map[inst->dst] = next++;
        if (inst->a >= 0 && inst->a < max_vid && map[inst->a] == -1)
            map[inst->a] = next++;
        if (inst->op != IR_CBR && inst->b >= 0 && inst->b < max_vid && map[inst->b] == -1)
            map[inst->b] = next++;
        /* IR_CALL's c/d are wide-HFA result eightbytes (defs); IR_RETURN's
         * c/d are the matching uses.  Both must be kept in the compaction. */
        if (inst->op == IR_CALL || inst->op == IR_RETURN
            || inst->op == IR_SELECT || inst->op == IR_VDDOT2 || ir_op_with_overflow(inst->op)) {
            if (inst->c >= 0 && inst->c < max_vid && map[inst->c] == -1)
                map[inst->c] = next++;
            if (inst->op != IR_SELECT && inst->op != IR_VDDOT2 && inst->d >= 0 && inst->d < max_vid && map[inst->d] == -1)
                map[inst->d] = next++;
        }
        if (inst->op == IR_CALL || inst->op == IR_ASM) {
            if (inst->op == IR_CALL && inst->call_callee >= 0
                && inst->call_callee < max_vid && map[inst->call_callee] == -1)
                map[inst->call_callee] = next++;
            for (int k = 0; k < inst->call_nargs; k++) {
                if (k >= IR_CALL_MAX_ARGS) break;
                int v = inst->call_args[k];
                if (v >= 0 && v < max_vid && map[v] == -1)
                    map[v] = next++;
            }
        }
    }

    /* Fast path: if ids are already 0..next-1 in identity order and metadata
     * capacity covers them, nothing needs to be rewritten or reallocated. */
    if (next == fn->next_value_id && fn->num_dbg_vars == 0
        && (fn->value_meta_cap == 0 || fn->next_value_id <= fn->value_meta_cap)) {
        int is_id = 1;
        for (int v = 0; v < next; v++) {
            if (map[v] != v) { is_id = 0; break; }
        }
        if (is_id) return;
    }

    /* Rewrite (skipping label/branch operand fields). */
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_LABEL || inst->op == IR_BR) continue;
        if (inst->op == IR_DBG_VALUE) {
            /* d==2 already carries the constant in float_imm; `a` is -1.
             * Otherwise map[] is -1 when the definition was optimized away
             * and the variable has no location over this range. */
            if (inst->d == 2) continue;
            if (inst->a >= 0 && inst->a < max_vid) inst->a = map[inst->a];
            if (inst->d == 1 && inst->b >= 0 && inst->b < max_vid)
                inst->b = map[inst->b];
            continue;
        }
        if (inst->dst >= 0 && inst->dst < max_vid) inst->dst = map[inst->dst];
        if (inst->a >= 0 && inst->a < max_vid) inst->a = map[inst->a];
        if (inst->op != IR_CBR && inst->b >= 0 && inst->b < max_vid) inst->b = map[inst->b];
        /* IR_RETURN reads c/d (the third/fourth wide-HFA eightbytes); IR_CALL
         * defines them.  Leaving them on pre-compaction ids made them alias
         * unrelated values, which then shared a register. */
        if (inst->op == IR_RETURN || inst->op == IR_CALL
            || inst->op == IR_SELECT || inst->op == IR_VDDOT2 || ir_op_with_overflow(inst->op)) {
            if (inst->c >= 0 && inst->c < max_vid) inst->c = map[inst->c];
            if (inst->op != IR_SELECT && inst->op != IR_VDDOT2 && inst->d >= 0 && inst->d < max_vid) inst->d = map[inst->d];
        }
        if (inst->op == IR_CALL || inst->op == IR_ASM) {
            if (inst->op == IR_CALL && inst->call_callee >= 0
                && inst->call_callee < max_vid)
                inst->call_callee = map[inst->call_callee];
            for (int k = 0; k < inst->call_nargs; k++) {
                if (k >= IR_CALL_MAX_ARGS) break;
                int v = inst->call_args[k];
                if (v >= 0 && v < max_vid) inst->call_args[k] = map[v];
            }
        }
    }

    /* Stack-resident debug variables point at their IR_ALLOCA id, which the
     * compaction above moved.  A -1 here means the alloca was promoted away,
     * in which case IR_DBG_VALUE markers describe the variable instead. */
    for (size_t i = 0; i < fn->num_dbg_vars; i++) {
        int slot = fn->dbg_vars[i].alloca_ssa;
        fn->dbg_vars[i].alloca_ssa =
            (slot >= 0 && slot < max_vid) ? map[slot] : -1;
    }

    /* Remap per-value metadata (width / signedness / float) through the same
     * map so codegen reads correct type info for the compacted ids. */
    if (fn->value_meta_cap > 0) {
        int *old_width = fn->value_width;
        int *old_unsigned = fn->value_is_unsigned;
        int *old_float = fn->value_is_float;
        /* The metadata arrays only cover value ids [0, value_meta_cap).
         * mem2reg (and other passes) can raise next_value_id past that cap
         * by emitting φ values whose metadata is never set, so the old
         * arrays may be shorter than next_value_id.  Grow them (zero-filled)
         * before the copy below, otherwise the copy reads out of bounds and
         * strews heap garbage through the new arrays — which later misleads
         * regalloc's classifier and crashes codegen. */
        if (fn->next_value_id > fn->value_meta_cap) {
            int old_cap = fn->value_meta_cap;
            int grow = old_cap ? old_cap : 16;
            while (grow < fn->next_value_id) grow *= 2;
            old_width = xrealloc(old_width, grow * sizeof(int));
            old_unsigned = xrealloc(old_unsigned, grow * sizeof(int));
            old_float = xrealloc(old_float, grow * sizeof(int));
            for (int i = old_cap; i < grow; i++) {
                old_width[i] = 4;
                old_unsigned[i] = 0;
                old_float[i] = 0;
            }
            fn->value_meta_cap = grow;
        }
        /* Remap into reusable scratch, then copy back into the function's
         * existing metadata arrays (grown if needed) instead of allocating
         * three fresh arrays and freeing the old ones on every renumber. */
        static int *g_ren_w, *g_ren_u, *g_ren_f;
        static int g_ren_meta_cap;
        if (next > g_ren_meta_cap) {
            int nc = g_ren_meta_cap ? g_ren_meta_cap * 2 : 256;
            while (nc < next) nc *= 2;
            g_ren_w = xrealloc(g_ren_w, (size_t)nc * sizeof(int));
            g_ren_u = xrealloc(g_ren_u, (size_t)nc * sizeof(int));
            g_ren_f = xrealloc(g_ren_f, (size_t)nc * sizeof(int));
            g_ren_meta_cap = nc;
        }
        for (int nv = 0; nv < next; nv++) {
            g_ren_w[nv] = 4;
            g_ren_u[nv] = 0;
            g_ren_f[nv] = 0;
        }
        for (int ov = 0; ov < fn->next_value_id; ov++) {
            int nv = map[ov];
            if (nv < 0) continue;
            g_ren_w[nv] = old_width[ov];
            g_ren_u[nv] = old_unsigned[ov];
            g_ren_f[nv] = old_float[ov];
        }
        if (fn->value_meta_cap < next) {
            int grow = fn->value_meta_cap ? fn->value_meta_cap : 16;
            while (grow < next) grow *= 2;
            old_width = xrealloc(old_width, (size_t)grow * sizeof(int));
            old_unsigned = xrealloc(old_unsigned, (size_t)grow * sizeof(int));
            old_float = xrealloc(old_float, (size_t)grow * sizeof(int));
            fn->value_meta_cap = grow;
        }
        fn->value_width = old_width;
        fn->value_is_unsigned = old_unsigned;
        fn->value_is_float = old_float;
        memcpy(fn->value_width, g_ren_w, (size_t)next * sizeof(int));
        memcpy(fn->value_is_unsigned, g_ren_u, (size_t)next * sizeof(int));
        memcpy(fn->value_is_float, g_ren_f, (size_t)next * sizeof(int));
    }

    fn->next_value_id = next;
}

/* ================================================================== */
/* scalar_cleanup — iterative fixed-point loop + renumber              */
/* ================================================================== */

void scalar_cleanup(IRFunction *fn) {
    const_cache_invalidate();
    peephole_o1_mode = 0;
    for (;;) {
        int changed = 0;
        changed |= scalar_constfold(fn);
        changed |= scalar_peephole(fn);
        changed |= scalar_dce(fn);
        if (!changed) break;
    }
    scalar_renumber(fn);
}


/* Drop `dst = COPY x` when the same block later redefines dst with no use
 * of dst in between (out-of-SSA residue from folded `if (1) acc += i`). */
static int scalar_kill_shadowed_copies(IRFunction *fn) {
    if (!fn || fn->insts.len < 2) return 0;
    char *kill = NULL;
    int changed = 0;
    size_t bpos = 0, bstart = 0, bend = 0;
    while (scalar_next_block(&fn->insts, &bpos, &bstart, &bend)) {
        for (size_t i = bstart; i < bend; i++) {
            IRInst *in = &fn->insts.data[i];
            if (in->op != IR_COPY || in->dst < 0) continue;
            IRValue d = in->dst;
            int shadowed = 0, used = 0;
            for (size_t j = i + 1; j < bend; j++) {
                IRInst *u = &fn->insts.data[j];
                if (u->op != IR_DBG_VALUE) {
                    if (u->op != IR_ADDR && u->a == d) used = 1;
                    if (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM
                        && u->b == d)
                        used = 1;
                    if ((u->op == IR_SELECT || u->op == IR_RETURN || u->op == IR_VDDOT2) && u->c == d)
                        used = 1;
                    if (u->op == IR_RETURN && u->d == d)
                        used = 1;
                    if ((cp_op_vec_store(u->op) || u->op == IR_VNARROW) && u->dst == d)
                        used = 1;
                    if (u->op == IR_CALL || u->op == IR_ASM) {
                        if (u->op == IR_CALL && u->call_callee == d) used = 1;
                        for (int k = 0; k < u->call_nargs; k++)
                            if (u->call_args[k] == d) used = 1;
                    }
                }
                if (used) break;
                if (u->dst == d && u->op != IR_DBG_VALUE) {
                    shadowed = 1;
                    break;
                }
            }
            if (shadowed && !used) {
                if (!kill) {
                    kill = xmalloc(fn->insts.len);
                    memset(kill, 0, fn->insts.len);
                }
                kill[i] = 1;
                changed = 1;
            }
        }
    }
    if (changed) {
        size_t w = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            if (kill[i]) continue;
            if (w != i) fn->insts.data[w] = fn->insts.data[i];
            w++;
        }
        fn->insts.len = w;
        free(kill);
    }
    return changed;
}

void scalar_opt_o1(IRFunction *fn) {
    peephole_o1_mode = 1;
    g_cc_shared = 1;
    int any_changed = 0;
    for (int iter = 0; iter < 16; iter++) {
        int changed = 0;
        /* Before this iteration folds uses away. */
        mark_used_int_consts(fn);
        changed |= scalar_kill_shadowed_copies(fn);
        if (opt_pass_flag_enabled(OPT_PF_TREE_COPY_PROP))
            changed |= scalar_copyprop(fn);
        const_cache_invalidate();
        int c;
        c = scalar_constfold(fn);
        if (c) { changed = 1; const_cache_invalidate(); }
        if (opt_pass_flag_enabled(OPT_PF_PEEPHOLE)) {
            c = scalar_peephole(fn);
            if (c) { changed = 1; const_cache_invalidate(); }
            c = scalar_strength_reduce(fn);
            if (c) { changed = 1; const_cache_invalidate(); }
        }
        c = scalar_cfg_simplify(fn);
        if (c) { changed = 1; const_cache_invalidate(); }
        if (opt_pass_flag_enabled(OPT_PF_TREE_DCE) && opt_pass_flag_enabled(OPT_PF_DCE))
            changed |= scalar_dce_o1(fn);
        const_cache_invalidate();
        if (!changed) break;
        any_changed = 1;
    }
    g_cc_shared = 0;
    const_cache_invalidate();
    peephole_o1_mode = 0;
    if (any_changed)
        scalar_renumber(fn);
}





