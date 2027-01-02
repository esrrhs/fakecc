#include "fakecc/scev.h"
#include "fakecc/opt.h"
#include "fakecc/cfg.h"
#include "fakecc/domtree.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>

/* ================================================================== */
/* Bit / modular arithmetic helpers                                    */
/* ================================================================== */

static uint64_t scev_umask(int w) {
    if (w >= 8) return ~(uint64_t)0;
    if (w == 4) return 0xFFFFFFFFULL;
    if (w == 2) return 0xFFFFULL;
    return 0xFFULL;
}

static int64_t scev_sext_i64(uint64_t u, int w) {
    if (w >= 8) return (int64_t)u;
    if (w == 4) return (int64_t)(int32_t)(uint32_t)u;
    if (w == 2) return (int64_t)(int16_t)(uint16_t)u;
    return (int64_t)(int8_t)(uint8_t)u;
}

static int64_t scev_trunc(uint64_t u, int w, int is_unsigned) {
    uint64_t m = u & scev_umask(w);
    if (is_unsigned) return (int64_t)m;
    return scev_sext_i64(m, w);
}

static int scev_is_pow2(uint64_t x) {
    return x != 0 && (x & (x - 1)) == 0;
}

static int scev_ctz64(uint64_t x) {
    if (x == 0) return 64;
    int c = 0;
    while ((x & 1ULL) == 0) { x >>= 1; c++; }
    return c;
}

/* Modular inverse of odd a modulo 2^64 (Newton's method). */
static uint64_t scev_modinv_odd(uint64_t a) {
    uint64_t x = a;
    for (int i = 0; i < 6; i++)
        x = x * (2ULL - a * x);
    return x;
}

/* ================================================================== */
/* IR helpers                                                          */
/* ================================================================== */

static void scev_set_value_meta(IRFunction *fn, int v, int width,
                                int is_unsigned, int is_float) {
    if (!fn || !fn->value_width || v < 0) return;
    if (v >= fn->value_meta_cap) {
        int old_cap = fn->value_meta_cap;
        int grow = old_cap ? old_cap : 32;
        while (grow <= v) grow *= 2;
        fn->value_width = xrealloc(fn->value_width, (size_t)grow * sizeof(int));
        fn->value_is_unsigned = xrealloc(fn->value_is_unsigned,
                                         (size_t)grow * sizeof(int));
        fn->value_is_float = xrealloc(fn->value_is_float,
                                      (size_t)grow * sizeof(int));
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

static int scev_val_width(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_width || v < 0 || v >= fn->value_meta_cap) return 4;
    return fn->value_width[v];
}

static int scev_val_unsigned(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_is_unsigned || v < 0 || v >= fn->value_meta_cap)
        return 0;
    return fn->value_is_unsigned[v];
}

static int scev_val_float(const IRFunction *fn, IRValue v) {
    if (!fn || !fn->value_is_float || v < 0 || v >= fn->value_meta_cap)
        return 0;
    return fn->value_is_float[v];
}

static IRInst scev_make_inst(IROpcode op, IRValue dst, IRValue a, IRValue b,
                             int64_t imm, int width, int is_unsigned,
                             SourceLoc loc) {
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
    in.is_float = 0;
    in.loc = loc;
    return in;
}

static int scev_op_vec_store(IROpcode op) {
    return (op >= IR_VADD && op <= IR_VDAXPY)
        || op == IR_VNARROW;
}

static int scev_inst_uses_val(const IRInst *in, IRValue v) {
    if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_DBG_VALUE)
        return 0;
    if (in->op != IR_ADDR && in->a == v) return 1;
    if (in->op != IR_CBR && in->op != IR_CALL && in->op != IR_ASM
        && in->b == v) return 1;
    if (scev_op_vec_store(in->op) && in->dst == v) return 1;
    if (in->op == IR_RETURN || in->op == IR_SELECT) {
        if (in->c == v) return 1;
        if (in->op == IR_RETURN && in->d == v) return 1;
    }
    if (in->op == IR_CALL || in->op == IR_ASM) {
        if (in->op == IR_CALL && in->call_callee == v) return 1;
        for (int k = 0; k < in->call_nargs; k++)
            if (in->call_args[k] == v) return 1;
    }
    return 0;
}

static int scev_inst_defines_val(const IRInst *in, IRValue v) {
    if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
        || in->op == IR_BR_TABLE || in->op == IR_RETURN
        || in->op == IR_STORE || in->op == IR_STORE_PTR
        || in->op == IR_DBG_VALUE || in->op == IR_JMP_PTR
        || in->op == IR_LONGJMP || in->op == IR_STACK_RESTORE
        || scev_op_vec_store(in->op))
        return 0;
    if (in->dst == v) return 1;
    if ((in->op == IR_ADDO || in->op == IR_SUBO || in->op == IR_MULO)
        && in->c == v)
        return 1;
    if (in->op == IR_CALL && (in->c == v || in->d == v))
        return 1;
    return 0;
}

static int scev_replace_use(IRInst *in, IRValue from, IRValue to) {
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
    if (scev_op_vec_store(in->op) && in->dst == from) {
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

static int scev_fn_has_nonlocal_cf(const IRFunction *fn) {
    for (size_t i = 0; i < fn->insts.len; i++) {
        IROpcode op = fn->insts.data[i].op;
        if (op == IR_LADDR || op == IR_JMP_PTR || op == IR_LONGJMP)
            return 1;
    }
    return 0;
}

static int scev_inst_safe_to_delete_loop(const IRInst *in) {
    if (in->is_volatile) return 0;
    switch (in->op) {
    case IR_CONST:
    case IR_ADD: case IR_SUB: case IR_MUL: case IR_UMULH:
    case IR_ADDO: case IR_SUBO: case IR_MULO:
    case IR_NEG: case IR_BAND: case IR_BOR: case IR_BXOR: case IR_BNOT:
    case IR_SHL: case IR_SHR: case IR_ROL:
    case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
    case IR_FADD: case IR_FSUB: case IR_FMUL: case IR_FDIV: case IR_FCMP:
    case IR_SITOFP: case IR_FPTOSI: case IR_FPEXT: case IR_FPTRUNC:
    case IR_COPY: case IR_SELECT: case IR_BITCAST:
    case IR_LABEL: case IR_BR: case IR_CBR:
    case IR_SEXT: case IR_ZEXT: case IR_TRUNC:
    case IR_GADDR: case IR_GADDR_TLS: case IR_FADDR: case IR_ADDR:
    case IR_DBG_VALUE:
        return 1;
    default:
        /* Conservatively disallow DIV/MOD (may trap), LOAD/STORE, CALL, ASM,
         * RETURN, BR_TABLE, DYN_ALLOCA, vector ops, etc. */
        return 0;
    }
}

/* ================================================================== */
/* SCEV Expression AST (Arena-allocated per loop)                      */
/* ================================================================== */

typedef enum {
    SCEV_UNKNOWN = 0,
    SCEV_CONST,
    SCEV_INVARIANT,
    SCEV_ADD_REC,    /* {base, +, step}_L (1st or 2nd order) */
    SCEV_LAST_ITER,  /* init if niter==0, else expr(niter-1) */
    SCEV_BINOP,      /* op(a, b) */
    SCEV_UNOP        /* op(a) */
} ScevKind;

typedef struct ScevExpr ScevExpr;
struct ScevExpr {
    ScevKind kind;
    int width;       /* 1, 2, 4, or 8 */
    int is_unsigned; /* 0 or 1 */
    IROpcode op;     /* for BINOP / UNOP */
    int64_t cval;    /* for CONST */
    IRValue val;     /* for INVARIANT */
    ScevExpr *a;     /* base / init / lhs / unary operand */
    ScevExpr *b;     /* step / last_expr / rhs */
};

typedef struct ScevArena {
    ScevExpr *pool;
    int len;
    int cap;
} ScevArena;

static void arena_init(ScevArena *ar) {
    ar->cap = 256;
    ar->len = 0;
    ar->pool = xmalloc((size_t)ar->cap * sizeof(ScevExpr));
}

static void arena_free(ScevArena *ar) {
    free(ar->pool);
    ar->pool = NULL;
    ar->len = ar->cap = 0;
}

static ScevExpr *arena_alloc(ScevArena *ar) {
    if (ar->len >= ar->cap) return NULL;
    ScevExpr *e = &ar->pool[ar->len++];
    memset(e, 0, sizeof(*e));
    e->val = -1;
    return e;
}

static ScevExpr *scev_mk_const(ScevArena *ar, int64_t c, int w, int uns) {
    ScevExpr *e = arena_alloc(ar);
    if (!e) return NULL;
    e->kind = SCEV_CONST;
    e->width = w;
    e->is_unsigned = uns;
    e->cval = scev_trunc((uint64_t)c, w, uns);
    return e;
}

static ScevExpr *scev_mk_inv(ScevArena *ar, IRValue v, int w, int uns) {
    ScevExpr *e = arena_alloc(ar);
    if (!e) return NULL;
    e->kind = SCEV_INVARIANT;
    e->width = w;
    e->is_unsigned = uns;
    e->val = v;
    return e;
}

static int scev_is_invariant(const ScevExpr *e) {
    if (!e) return 0;
    switch (e->kind) {
    case SCEV_CONST:
    case SCEV_INVARIANT:
        return 1;
    case SCEV_BINOP:
        return scev_is_invariant(e->a) && scev_is_invariant(e->b);
    case SCEV_UNOP:
        return scev_is_invariant(e->a);
    default:
        return 0;
    }
}

/* Order of an ADD_REC: 0 for invariant, 1 for {inv, +, inv},
 * 2 for {inv, +, {inv, +, inv}}, -1 otherwise. */
static int scev_order(const ScevExpr *e) {
    if (!e || e->kind == SCEV_UNKNOWN) return -1;
    if (scev_is_invariant(e)) return 0;
    if (e->kind == SCEV_ADD_REC) {
        if (!scev_is_invariant(e->a)) return -1;
        int so = scev_order(e->b);
        if (so == 0) return 1;
        if (so == 1) return 2;
        return -1;
    }
    return -1;
}

static ScevExpr *scev_mk_add_rec(ScevArena *ar, ScevExpr *base, ScevExpr *step,
                                 int w, int uns) {
    if (!base || !step) return NULL;
    if (step->kind == SCEV_CONST && ((uint64_t)step->cval & scev_umask(w)) == 0)
        return base;
    if (!scev_is_invariant(base)) return NULL;
    int so = scev_order(step);
    if (so != 0 && so != 1) return NULL;
    ScevExpr *e = arena_alloc(ar);
    if (!e) return NULL;
    e->kind = SCEV_ADD_REC;
    e->width = w;
    e->is_unsigned = uns;
    e->a = base;
    e->b = step;
    return e;
}

static ScevExpr *scev_mk_binop(ScevArena *ar, IROpcode op, ScevExpr *a,
                               ScevExpr *b, int w, int uns) {
    if (!a || !b) return NULL;
    ScevExpr *e = arena_alloc(ar);
    if (!e) return NULL;
    e->kind = SCEV_BINOP;
    e->op = op;
    e->width = w;
    e->is_unsigned = uns;
    e->a = a;
    e->b = b;
    return e;
}

static ScevExpr *scev_mk_unop(ScevArena *ar, IROpcode op, ScevExpr *a,
                              int w, int uns) {
    if (!a) return NULL;
    ScevExpr *e = arena_alloc(ar);
    if (!e) return NULL;
    e->kind = SCEV_UNOP;
    e->op = op;
    e->width = w;
    e->is_unsigned = uns;
    e->a = a;
    return e;
}

/* Algebraic chrec operations (exact modular arithmetic in width w). */
static ScevExpr *scev_neg(ScevArena *ar, ScevExpr *e, int w, int uns) {
    if (!e) return NULL;
    if (e->kind == SCEV_CONST)
        return scev_mk_const(ar, (int64_t)(-(uint64_t)e->cval), w, uns);
    if (e->kind == SCEV_ADD_REC && e->width == w) {
        ScevExpr *nb = scev_neg(ar, e->a, w, uns);
        ScevExpr *ns = scev_neg(ar, e->b, w, uns);
        return scev_mk_add_rec(ar, nb, ns, w, uns);
    }
    return scev_mk_unop(ar, IR_NEG, e, w, uns);
}

static ScevExpr *scev_add(ScevArena *ar, ScevExpr *a, ScevExpr *b,
                          int w, int uns) {
    if (!a || !b) return NULL;
    if (a->kind == SCEV_CONST && b->kind == SCEV_CONST)
        return scev_mk_const(ar, (int64_t)((uint64_t)a->cval + (uint64_t)b->cval),
                             w, uns);
    if (a->kind == SCEV_CONST && ((uint64_t)a->cval & scev_umask(w)) == 0
        && b->width == w)
        return b;
    if (b->kind == SCEV_CONST && ((uint64_t)b->cval & scev_umask(w)) == 0
        && a->width == w)
        return a;
    if (a->kind == SCEV_ADD_REC && a->width == w && scev_is_invariant(b))
        return scev_mk_add_rec(ar, scev_add(ar, a->a, b, w, uns), a->b, w, uns);
    if (b->kind == SCEV_ADD_REC && b->width == w && scev_is_invariant(a))
        return scev_mk_add_rec(ar, scev_add(ar, a, b->a, w, uns), b->b, w, uns);
    if (a->kind == SCEV_ADD_REC && b->kind == SCEV_ADD_REC
        && a->width == w && b->width == w) {
        ScevExpr *nb = scev_add(ar, a->a, b->a, w, uns);
        ScevExpr *ns = scev_add(ar, a->b, b->b, w, uns);
        return scev_mk_add_rec(ar, nb, ns, w, uns);
    }
    return scev_mk_binop(ar, IR_ADD, a, b, w, uns);
}

static ScevExpr *scev_sub(ScevArena *ar, ScevExpr *a, ScevExpr *b,
                          int w, int uns) {
    if (!a || !b) return NULL;
    if (a->kind == SCEV_CONST && b->kind == SCEV_CONST)
        return scev_mk_const(ar, (int64_t)((uint64_t)a->cval - (uint64_t)b->cval),
                             w, uns);
    if (b->kind == SCEV_CONST && ((uint64_t)b->cval & scev_umask(w)) == 0
        && a->width == w)
        return a;
    if (a->kind == SCEV_ADD_REC && a->width == w && scev_is_invariant(b))
        return scev_mk_add_rec(ar, scev_sub(ar, a->a, b, w, uns), a->b, w, uns);
    if (b->kind == SCEV_ADD_REC && b->width == w && scev_is_invariant(a))
        return scev_mk_add_rec(ar, scev_sub(ar, a, b->a, w, uns),
                               scev_neg(ar, b->b, w, uns), w, uns);
    if (a->kind == SCEV_ADD_REC && b->kind == SCEV_ADD_REC
        && a->width == w && b->width == w) {
        ScevExpr *nb = scev_sub(ar, a->a, b->a, w, uns);
        ScevExpr *ns = scev_sub(ar, a->b, b->b, w, uns);
        return scev_mk_add_rec(ar, nb, ns, w, uns);
    }
    return scev_mk_binop(ar, IR_SUB, a, b, w, uns);
}

static ScevExpr *scev_mul(ScevArena *ar, ScevExpr *a, ScevExpr *b,
                          int w, int uns) {
    if (!a || !b) return NULL;
    if (a->kind == SCEV_CONST && b->kind == SCEV_CONST)
        return scev_mk_const(ar, (int64_t)((uint64_t)a->cval * (uint64_t)b->cval),
                             w, uns);
    if (a->kind == SCEV_CONST && ((uint64_t)a->cval & scev_umask(w)) == 0)
        return scev_mk_const(ar, 0, w, uns);
    if (b->kind == SCEV_CONST && ((uint64_t)b->cval & scev_umask(w)) == 0)
        return scev_mk_const(ar, 0, w, uns);
    if (a->kind == SCEV_CONST && ((uint64_t)a->cval & scev_umask(w)) == 1
        && b->width == w)
        return b;
    if (b->kind == SCEV_CONST && ((uint64_t)b->cval & scev_umask(w)) == 1
        && a->width == w)
        return a;
    if (a->kind == SCEV_ADD_REC && a->width == w && scev_is_invariant(b))
        return scev_mk_add_rec(ar, scev_mul(ar, a->a, b, w, uns),
                               scev_mul(ar, a->b, b, w, uns), w, uns);
    if (b->kind == SCEV_ADD_REC && b->width == w && scev_is_invariant(a))
        return scev_mk_add_rec(ar, scev_mul(ar, a, b->a, w, uns),
                               scev_mul(ar, a, b->b, w, uns), w, uns);
    return scev_mk_binop(ar, IR_MUL, a, b, w, uns);
}

static ScevExpr *scev_trunc_expr(ScevArena *ar, ScevExpr *a, int w, int uns) {
    if (!a) return NULL;
    if (a->kind == SCEV_CONST)
        return scev_mk_const(ar, a->cval, w, uns);
    if (a->width == w) return a;
    /* Truncation distributes over modular addition and multiplication. */
    if (a->kind == SCEV_ADD_REC && a->width >= w) {
        ScevExpr *nb = scev_trunc_expr(ar, a->a, w, uns);
        ScevExpr *ns = scev_trunc_expr(ar, a->b, w, uns);
        return scev_mk_add_rec(ar, nb, ns, w, uns);
    }
    return scev_mk_unop(ar, IR_TRUNC, a, w, uns);
}

/* Advance an ADD_REC by +1 iteration: f(k) -> f(k + 1). */
static ScevExpr *scev_advance_one(ScevArena *ar, ScevExpr *e) {
    if (!e || e->kind != SCEV_ADD_REC) return e;
    int w = e->width, uns = e->is_unsigned;
    if (scev_order(e->b) == 0) {
        /* {b, +, s} -> {b + s, +, s} */
        return scev_mk_add_rec(ar, scev_add(ar, e->a, e->b, w, uns),
                               e->b, w, uns);
    }
    if (e->b->kind == SCEV_ADD_REC && scev_order(e->b->b) == 0) {
        /* {b, +, {s0, +, s1}} -> {b + s0, +, {s0 + s1, +, s1}} */
        ScevExpr *nb = scev_add(ar, e->a, e->b->a, w, uns);
        ScevExpr *ns0 = scev_add(ar, e->b->a, e->b->b, w, uns);
        ScevExpr *ns = scev_mk_add_rec(ar, ns0, e->b->b, w, uns);
        return scev_mk_add_rec(ar, nb, ns, w, uns);
    }
    return NULL;
}

/* ================================================================== */
/* Per-loop SCEV Analysis Context                                      */
/* ================================================================== */

typedef struct ScevCtx {
    IRFunction *fn;
    const CFG *cfg;
    const DomTree *dt;
    int nv;
    const int *inst_blk;
    const int *def_cnt;
    const int *udef;
    const char *is_const;
    const int64_t *cval;

    /* Current loop */
    int header;
    int latch;
    int exit_src;
    int exit_dst;
    int exit_cbr_i;
    char *in_loop;
    char *in_inner_loop;
    int *loop_def_cnt;
    int *loop_udef;      /* unique in-loop def index if loop_def_cnt[v]==1 */
    int *out_def_cnt;
    int *out_udef;

    ScevArena arena;
    char *visiting;
} ScevCtx;

/* Is target reachable from from staying inside in_loop without entering
 * header? Used to tell whether ldef_blk executes before at_blk in
 * the same iteration. */
static char  *g_scev_dfs_vis;
static int   *g_scev_dfs_stk;
static size_t g_scev_dfs_cap;

static void scev_dfs_ensure(size_t nb) {
    size_t need = nb ? nb : 1;
    if (need > g_scev_dfs_cap) {
        size_t nc = g_scev_dfs_cap ? g_scev_dfs_cap * 2 : 128;
        while (nc < need) nc *= 2;
        g_scev_dfs_vis = xrealloc(g_scev_dfs_vis, nc);
        g_scev_dfs_stk = xrealloc(g_scev_dfs_stk, nc * sizeof(int));
        g_scev_dfs_cap = nc;
    }
}

static int scev_can_reach_in_loop_no_header(const ScevCtx *ctx,
                                            int from, int target) {
    if (from == target) return 1;
    size_t nb = ctx->cfg->num;
    scev_dfs_ensure(nb);
    char *vis = g_scev_dfs_vis;
    memset(vis, 0, nb ? nb : 1);
    int *stk = g_scev_dfs_stk;
    size_t sp = 0;
    vis[from] = 1;
    stk[sp++] = from;
    int found = 0;
    while (sp > 0) {
        int cur = stk[--sp];
        const CFGBlock *cb = &ctx->cfg->blocks[cur];
        for (size_t s = 0; s < cb->num_succs; s++) {
            int nx = cb->succs[s];
            if (nx < 0 || (size_t)nx >= nb || !ctx->in_loop[nx]) continue;
            if (nx == ctx->header) continue;
            if (nx == target) { found = 1; break; }
            if (!vis[nx]) {
                vis[nx] = 1;
                stk[sp++] = nx;
            }
        }
        if (found) break;
    }
    return found;
}

/* Check if value x is loop-invariant and safe to reference at exit. */
static int scev_val_is_invariant(const ScevCtx *ctx, IRValue x) {
    if (x < 0 || x >= ctx->nv) return 0;
    if (ctx->loop_def_cnt[x] != 0) return 0;
    if (x == ctx->fn->sret_value) return 0;
    if (scev_val_float(ctx->fn, x)) return 0;
    int w = scev_val_width(ctx->fn, x);
    if (w != 1 && w != 2 && w != 4 && w != 8) return 0;
    if (ctx->def_cnt[x] == 1 && ctx->udef[x] >= 0) {
        int db = ctx->inst_blk[ctx->udef[x]];
        return db >= 0 && domtree_dominates(ctx->dt, db, ctx->header);
    }
    /* Multi-def outside loop (e.g. from an earlier if/else before header):
     * safe iff no definition is dominated by header (never redefined inside
     * or after the loop). */
    if (ctx->out_def_cnt[x] >= 1) {
        for (size_t i = 0; i < ctx->fn->insts.len; i++) {
            if (!scev_inst_defines_val(&ctx->fn->insts.data[i], x)) continue;
            int db = ctx->inst_blk[i];
            if (db < 0 || domtree_dominates(ctx->dt, ctx->header, db))
                return 0;
        }
        return 1;
    }
    return 0;
}

/* Find the preheader/initial SCEV of loop PHI v. */
static ScevExpr *scev_phi_init(ScevCtx *ctx, IRValue v) {
    int w = scev_val_width(ctx->fn, v);
    int uns = scev_val_unsigned(ctx->fn, v);

    /* Collect outside predecessors of header. */
    const CFGBlock *hb = &ctx->cfg->blocks[ctx->header];
    int out_preds[8];
    int n_out = 0;
    for (size_t p = 0; p < hb->num_preds; p++) {
        int pb = hb->preds[p];
        if (pb >= 0 && !ctx->in_loop[pb]) {
            if (n_out < 8) out_preds[n_out] = pb;
            n_out++;
        }
    }
    if (n_out <= 0 || n_out > 8) return NULL;

    /* Check if every outside pred defines v to the same const or invariant. */
    int found_all = 1;
    int have_const = 0;
    int64_t common_c = 0;
    IRValue common_v = -1;

    for (int pi = 0; pi < n_out; pi++) {
        int pb = out_preds[pi];
        int def_i = -1;
        for (size_t i = ctx->cfg->blocks[pb].end;
             i-- > ctx->cfg->blocks[pb].start; ) {
            if (scev_inst_defines_val(&ctx->fn->insts.data[i], v)) {
                def_i = (int)i;
                break;
            }
        }
        if (def_i < 0) { found_all = 0; break; }
        const IRInst *d = &ctx->fn->insts.data[def_i];
        int is_c = 0;
        int64_t cv = 0;
        IRValue iv = -1;
        if (d->op == IR_CONST && !d->is_float) {
            is_c = 1;
            cv = scev_trunc((uint64_t)d->imm, w, uns);
        } else if (d->op == IR_COPY && d->a >= 0 && d->a < ctx->nv
                   && d->a != v) {
            if (ctx->is_const[d->a]) {
                is_c = 1;
                cv = scev_trunc((uint64_t)ctx->cval[d->a], w, uns);
            } else if (scev_val_is_invariant(ctx, d->a)) {
                iv = d->a;
            } else {
                found_all = 0;
                break;
            }
        } else {
            found_all = 0;
            break;
        }
        if (pi == 0) {
            have_const = is_c;
            common_c = cv;
            common_v = iv;
        } else {
            if (is_c != have_const) { found_all = 0; break; }
            if (is_c && cv != common_c) { found_all = 0; break; }
            if (!is_c && iv != common_v) { found_all = 0; break; }
        }
    }

    if (found_all) {
        if (have_const)
            return scev_mk_const(&ctx->arena, common_c, w, uns);
        if (common_v >= 0) {
            int cw = scev_val_width(ctx->fn, common_v);
            ScevExpr *ie = scev_mk_inv(&ctx->arena, common_v, cw,
                                       scev_val_unsigned(ctx->fn, common_v));
            if (cw > w) return scev_trunc_expr(&ctx->arena, ie, w, uns);
            if (cw == w) return ie;
            return NULL;
        }
    }

    /* Fallback: single outside definition of v dominating header. */
    if (ctx->out_def_cnt[v] == 1 && ctx->out_udef[v] >= 0) {
        int od = ctx->out_udef[v];
        int ob = ctx->inst_blk[od];
        if (ob >= 0 && domtree_dominates(ctx->dt, ob, ctx->header)) {
            const IRInst *d = &ctx->fn->insts.data[od];
            if (d->op == IR_CONST && !d->is_float)
                return scev_mk_const(&ctx->arena, d->imm, w, uns);
            if (d->op == IR_COPY && d->a >= 0 && d->a < ctx->nv && d->a != v) {
                if (ctx->is_const[d->a])
                    return scev_mk_const(&ctx->arena, ctx->cval[d->a], w, uns);
                if (scev_val_is_invariant(ctx, d->a)
                    && scev_val_width(ctx->fn, d->a) == w)
                    return scev_mk_inv(&ctx->arena, d->a, w, uns);
            }
        }
    }
    return NULL;
}

/* Determine whether reading PHI v (whose unique in-loop def is ldef_i
 * in block lb) at at_inst_i (in block at_blk) sees v_before (0),
 * v_after (1), or ambiguous (-1). */
static int scev_phi_phase(const ScevCtx *ctx, int ldef_i, int lb,
                          int at_inst_i, int at_blk) {
    if (at_blk == lb) {
        if (at_inst_i > ldef_i) return 1;
        return 0;
    }
    int reaches = scev_can_reach_in_loop_no_header(ctx, lb, at_blk);
    if (!reaches) return 0;
    if (domtree_dominates(ctx->dt, lb, at_blk)) return 1;
    return -1;
}

static ScevExpr *scev_analyze_val(ScevCtx *ctx, IRValue v,
                                  int at_inst_i, int at_blk, int depth);

/* Try to express cur as target_phi + delta (peeling COPY/ADD/SUB chains).
 * Returns delta as a ScevExpr if cur is linearly derived from target_phi
 * with coefficient +1, else NULL. */
static ScevExpr *scev_extract_linear_delta(ScevCtx *ctx, IRValue cur,
                                           IRValue target_phi, int w, int uns,
                                           int at_inst_i, int at_blk,
                                           int depth) {
    (void)at_inst_i;
    (void)at_blk;
    if (depth > 10 || cur < 0 || cur >= ctx->nv) return NULL;
    if (cur == target_phi)
        return scev_mk_const(&ctx->arena, 0, w, uns);
    if (ctx->def_cnt[cur] != 1 || ctx->udef[cur] < 0) return NULL;
    int di = ctx->udef[cur];
    int db = ctx->inst_blk[di];
    if (db < 0 || !ctx->in_loop[db] || ctx->in_inner_loop[db]) return NULL;
    const IRInst *in = &ctx->fn->insts.data[di];
    if (in->is_float) return NULL;
    if (in->op == IR_COPY)
        return scev_extract_linear_delta(ctx, in->a, target_phi, w, uns,
                                         di, db, depth + 1);
    if (in->op == IR_ADD && in->width == w) {
        ScevExpr *d1 = scev_extract_linear_delta(ctx, in->a, target_phi, w, uns,
                                                 di, db, depth + 1);
        if (d1) {
            ScevExpr *rhs = scev_analyze_val(ctx, in->b, di, db, depth + 1);
            if (rhs && rhs->width == w && scev_order(rhs) >= 0)
                return scev_add(&ctx->arena, d1, rhs, w, uns);
        }
        ScevExpr *d2 = scev_extract_linear_delta(ctx, in->b, target_phi, w, uns,
                                                 di, db, depth + 1);
        if (d2) {
            ScevExpr *lhs = scev_analyze_val(ctx, in->a, di, db, depth + 1);
            if (lhs && lhs->width == w && scev_order(lhs) >= 0)
                return scev_add(&ctx->arena, d2, lhs, w, uns);
        }
    }
    if (in->op == IR_SUB && in->width == w) {
        ScevExpr *d1 = scev_extract_linear_delta(ctx, in->a, target_phi, w, uns,
                                                 di, db, depth + 1);
        if (d1) {
            ScevExpr *rhs = scev_analyze_val(ctx, in->b, di, db, depth + 1);
            if (rhs && rhs->width == w && scev_order(rhs) >= 0)
                return scev_sub(&ctx->arena, d1, rhs, w, uns);
        }
    }
    return NULL;
}

static ScevExpr *scev_analyze_val(ScevCtx *ctx, IRValue v,
                                  int at_inst_i, int at_blk, int depth) {
    if (depth > 16 || v < 0 || v >= ctx->nv) return NULL;
    if (scev_val_float(ctx->fn, v)) return NULL;
    int w = scev_val_width(ctx->fn, v);
    int uns = scev_val_unsigned(ctx->fn, v);
    if (w != 1 && w != 2 && w != 4 && w != 8) return NULL;

    /* 1. Compile-time constant */
    if (ctx->is_const[v])
        return scev_mk_const(&ctx->arena, ctx->cval[v], w, uns);

    /* 2. Loop-invariant SSA value */
    if (ctx->loop_def_cnt[v] == 0) {
        if (scev_val_is_invariant(ctx, v))
            return scev_mk_inv(&ctx->arena, v, w, uns);
        return NULL;
    }

    /* 3. Multi-def inside loop -> unknown */
    if (ctx->loop_def_cnt[v] != 1) return NULL;

    int ldef_i = ctx->loop_udef[v];
    if (ldef_i < 0) return NULL;
    int lb = ctx->inst_blk[ldef_i];
    if (lb < 0 || !ctx->in_loop[lb] || ctx->in_inner_loop[lb]) return NULL;

    /* 4. Single-def value defined exclusively inside the loop (non-PHI) */
    if (ctx->out_def_cnt[v] == 0) {
        if (lb == at_blk) {
            if (ldef_i >= at_inst_i) return NULL;
        } else {
            if (!domtree_dominates(ctx->dt, lb, at_blk)) return NULL;
        }
        const IRInst *in = &ctx->fn->insts.data[ldef_i];
        if (in->is_float) return NULL;
        int iw = in->width ? in->width : w;
        int iuns = in->is_unsigned ? 1 : 0;

        switch (in->op) {
        case IR_CONST:
            return scev_mk_const(&ctx->arena, in->imm, iw, iuns);
        case IR_COPY:
            return scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
        case IR_ADD: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            ScevExpr *rb = scev_analyze_val(ctx, in->b, ldef_i, lb, depth + 1);
            return scev_add(&ctx->arena, la, rb, iw, iuns);
        }
        case IR_SUB: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            ScevExpr *rb = scev_analyze_val(ctx, in->b, ldef_i, lb, depth + 1);
            return scev_sub(&ctx->arena, la, rb, iw, iuns);
        }
        case IR_MUL: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            ScevExpr *rb = scev_analyze_val(ctx, in->b, ldef_i, lb, depth + 1);
            return scev_mul(&ctx->arena, la, rb, iw, iuns);
        }
        case IR_NEG: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            return scev_neg(&ctx->arena, la, iw, iuns);
        }
        case IR_BNOT: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            if (!la) return NULL;
            if (la->kind == SCEV_CONST)
                return scev_mk_const(&ctx->arena, (int64_t)(~(uint64_t)la->cval),
                                     iw, iuns);
            return scev_mk_unop(&ctx->arena, IR_BNOT, la, iw, iuns);
        }
        case IR_SHL: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            ScevExpr *rb = scev_analyze_val(ctx, in->b, ldef_i, lb, depth + 1);
            if (!la || !rb) return NULL;
            if (rb->kind == SCEV_CONST && rb->cval >= 0 && rb->cval < iw * 8) {
                uint64_t factor = (uint64_t)1 << (int)rb->cval;
                ScevExpr *fc = scev_mk_const(&ctx->arena, (int64_t)factor,
                                             iw, iuns);
                return scev_mul(&ctx->arena, la, fc, iw, iuns);
            }
            return scev_mk_binop(&ctx->arena, IR_SHL, la, rb, iw, iuns);
        }
        case IR_SHR:
        case IR_BAND:
        case IR_BOR:
        case IR_BXOR: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            ScevExpr *rb = scev_analyze_val(ctx, in->b, ldef_i, lb, depth + 1);
            if (!la || !rb) return NULL;
            if (la->kind == SCEV_CONST && rb->kind == SCEV_CONST) {
                uint64_t lu = (uint64_t)la->cval & scev_umask(iw);
                uint64_t ru = (uint64_t)rb->cval & scev_umask(iw);
                uint64_t res = 0;
                if (in->op == IR_BAND) res = lu & ru;
                else if (in->op == IR_BOR) res = lu | ru;
                else if (in->op == IR_BXOR) res = lu ^ ru;
                else if (in->op == IR_SHR) {
                    if (ru >= (uint64_t)(iw * 8)) return NULL;
                    if (iuns) res = lu >> ru;
                    else res = (uint64_t)(scev_sext_i64(lu, iw) >> ru);
                }
                return scev_mk_const(&ctx->arena, (int64_t)res, iw, iuns);
            }
            return scev_mk_binop(&ctx->arena, in->op, la, rb, iw, iuns);
        }
        case IR_TRUNC: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            return scev_trunc_expr(&ctx->arena, la, iw, iuns);
        }
        case IR_SEXT:
        case IR_ZEXT: {
            ScevExpr *la = scev_analyze_val(ctx, in->a, ldef_i, lb, depth + 1);
            if (!la) return NULL;
            if (la->kind == SCEV_CONST) {
                int sw = la->width;
                int64_t ext = (in->op == IR_ZEXT)
                    ? (int64_t)((uint64_t)la->cval & scev_umask(sw))
                    : scev_sext_i64((uint64_t)la->cval, sw);
                return scev_mk_const(&ctx->arena, ext, iw, iuns);
            }
            /* Keep SEXT/ZEXT outside ADD_REC to preserve exact wrap-around! */
            return scev_mk_unop(&ctx->arena, in->op, la, iw, iuns);
        }
        default:
            return NULL;
        }
    }

    /* 5. Loop-header PHI (defined both outside and once inside L) */
    if (ctx->visiting[v]) return NULL;
    if (!domtree_dominates(ctx->dt, lb, ctx->latch)) return NULL;

    int phase = scev_phi_phase(ctx, ldef_i, lb, at_inst_i, at_blk);
    if (phase < 0) return NULL;

    ScevExpr *init = scev_phi_init(ctx, v);
    if (!init) return NULL;

    ctx->visiting[v] = 1;
    const IRInst *ld = &ctx->fn->insts.data[ldef_i];
    ScevExpr *result = NULL;

    if (!ld->is_float) {
        ScevExpr *delta = NULL;
        if (ld->op == IR_COPY) {
            delta = scev_extract_linear_delta(ctx, ld->a, v, w, uns,
                                              ldef_i, lb, depth + 1);
        } else if (ld->op == IR_ADD && ld->width == w) {
            if (ld->a == v)
                delta = scev_analyze_val(ctx, ld->b, ldef_i, lb, depth + 1);
            else if (ld->b == v)
                delta = scev_analyze_val(ctx, ld->a, ldef_i, lb, depth + 1);
        } else if (ld->op == IR_SUB && ld->width == w && ld->a == v) {
            ScevExpr *rhs = scev_analyze_val(ctx, ld->b, ldef_i, lb, depth + 1);
            if (rhs) delta = scev_neg(&ctx->arena, rhs, w, uns);
        }

        if (delta && delta->width == w && scev_order(delta) >= 0) {
            ScevExpr *rec = scev_mk_add_rec(&ctx->arena, init, delta, w, uns);
            if (rec) {
                if (phase == 1) result = scev_advance_one(&ctx->arena, rec);
                else result = rec;
            }
        } else if (ld->op == IR_COPY) {
            /* Non-self-referential overwrite: v = expr(k) each iteration. */
            ScevExpr *ex = scev_analyze_val(ctx, ld->a, ldef_i, lb, depth + 1);
            if (ex && ex->width == w) {
                if (phase == 1) {
                    result = ex;
                } else {
                    ScevExpr *li = arena_alloc(&ctx->arena);
                    if (li) {
                        li->kind = SCEV_LAST_ITER;
                        li->width = w;
                        li->is_unsigned = uns;
                        li->a = init;
                        li->b = ex;
                        result = li;
                    }
                }
            }
        }
    }

    ctx->visiting[v] = 0;
    return result;
}

/* ================================================================== */
/* Exact Number of Iterations (niter) Analysis                         */
/* ================================================================== */

typedef struct ScevNiter {
    int valid;
    int is_const;       /* 1 if compile-time constant trip count */
    uint64_t const_val; /* exact number of back-edges taken */

    /* Symbolic niter (when is_const == 0):
     *   width: 4 or 8 (unsigned niter width)
     *   cmp_uns: comparison signedness (for 0-trip guard)
     *   kind:
     *     0 = NE with odd step: ((bound - base) * modinv)
     *     1 = EQ: (base == bound) ? 1 : 0
     *     2 = LT/GT with step +/-1: (base <op> bound) ? delta : 0
     *     3 = LT/GT with step +/-2^p (bound proven no-wrap):
     *         (base <op> bound) ? (((delta - 1) >> p) + 1) : 0
     *     4 = LE/GE with step +/-2^p (bound proven no-wrap):
     *         (base <op> bound) ? ((delta >> p) + 1) : 0
     */
    int kind;
    int width;          /* 4 or 8 */
    int cmp_uns;        /* 0 or 1 */
    IROpcode cmp_op;    /* continue comparison op */
    ScevExpr *base;     /* loop-invariant */
    ScevExpr *bound;    /* loop-invariant */
    int dir;            /* +1 if bound - base, -1 if base - bound */
    uint64_t mul_factor;/* for kind 0 (modinv) */
    int shift_amt;      /* for kind 3/4 (log2(|step|)) */
} ScevNiter;

static IROpcode scev_negate_cmp(IROpcode op) {
    switch (op) {
    case IR_LT: return IR_GE;
    case IR_LE: return IR_GT;
    case IR_GT: return IR_LE;
    case IR_GE: return IR_LT;
    case IR_EQ: return IR_NE;
    case IR_NE: return IR_EQ;
    default:    return IR_EQ;
    }
}

static IROpcode scev_swap_cmp(IROpcode op) {
    switch (op) {
    case IR_LT: return IR_GT;
    case IR_LE: return IR_GE;
    case IR_GT: return IR_LT;
    case IR_GE: return IR_LE;
    case IR_EQ: return IR_EQ;
    case IR_NE: return IR_NE;
    default:    return IR_EQ;
    }
}

/* Can we prove that loop-invariant e (width w, signedness uns) satisfies
 * e <= MAX_VAL - margin (if check_upper) or e >= MIN_VAL + margin (if
 * !check_upper)? Used for overflow-safe LE/GE and |step| > 1. */
static int scev_bound_has_headroom(const ScevCtx *ctx, const ScevExpr *e,
                                   int w, int uns, uint64_t margin,
                                   int check_upper) {
    if (!e || margin == 0) return 1;
    uint64_t umask = scev_umask(w);
    if (e->kind == SCEV_CONST) {
        if (uns) {
            uint64_t v = (uint64_t)e->cval & umask;
            if (check_upper) return margin <= umask && v <= umask - margin;
            else return v >= margin;
        } else {
            int64_t smax = (w == 8) ? 9223372036854775807LL : 2147483647LL;
            int64_t smin = (w == 8) ? (-9223372036854775807LL - 1)
                                    : (-2147483647LL - 1);
            int64_t v = scev_sext_i64((uint64_t)e->cval, w);
            if (margin > (uint64_t)smax) return 0;
            if (check_upper) return v <= smax - (int64_t)margin;
            else return v >= smin + (int64_t)margin;
        }
    }
    if (e->kind == SCEV_INVARIANT && ctx->def_cnt[e->val] == 1
        && ctx->udef[e->val] >= 0) {
        const IRInst *in = &ctx->fn->insts.data[ctx->udef[e->val]];
        if (in->op == IR_ZEXT && in->a >= 0 && in->a < ctx->nv) {
            int sw = scev_val_width(ctx->fn, in->a);
            if (sw > 0 && sw < w) {
                uint64_t sub_max = scev_umask(sw);
                if (check_upper) {
                    uint64_t hi = uns ? umask : (umask >> 1);
                    return margin <= hi && sub_max <= hi - margin;
                }
                if (!uns) {
                    uint64_t abs_smin = (w == 8) ? (1ULL << 63) : (1ULL << 31);
                    return margin <= abs_smin;
                }
            }
        }
        if (in->op == IR_SEXT && in->a >= 0 && in->a < ctx->nv && !uns) {
            int sw = scev_val_width(ctx->fn, in->a);
            if (sw > 0 && sw < w) {
                uint64_t sub_hi = scev_umask(sw) >> 1;
                uint64_t hi = umask >> 1;
                return margin <= hi && sub_hi <= hi - margin;
            }
        }
        if (in->op == IR_BAND && in->b >= 0 && in->b < ctx->nv
            && ctx->is_const[in->b]) {
            uint64_t mask = (uint64_t)ctx->cval[in->b] & umask;
            uint64_t hi = uns ? umask : (umask >> 1);
            if (mask <= hi && check_upper)
                return margin <= hi && mask <= hi - margin;
            if (mask <= hi && !check_upper && !uns) {
                uint64_t abs_smin = (w == 8) ? (1ULL << 63) : (1ULL << 31);
                return margin <= abs_smin;
            }
        }
    }
    return 0;
}

static int scev_compute_niter(ScevCtx *ctx, ScevNiter *out) {
    memset(out, 0, sizeof(*out));
    const IRInst *cbr = &ctx->fn->insts.data[ctx->exit_cbr_i];
    if (cbr->op != IR_CBR || cbr->a < 0 || cbr->a >= ctx->nv) return 0;

    int t_blk = cfg_find_label(ctx->cfg, (int)cbr->imm);
    int f_blk = cfg_find_label(ctx->cfg, cbr->b);
    int exit_on_true = -1;
    if (t_blk == ctx->exit_dst && f_blk >= 0 && ctx->in_loop[f_blk])
        exit_on_true = 1;
    else if (f_blk == ctx->exit_dst && t_blk >= 0 && ctx->in_loop[t_blk])
        exit_on_true = 0;
    else
        return 0;

    IRValue cond = cbr->a;
    for (int p = 0; p < 4 && cond >= 0 && cond < ctx->nv; p++) {
        if (ctx->def_cnt[cond] != 1 || ctx->udef[cond] < 0) break;
        const IRInst *ci = &ctx->fn->insts.data[ctx->udef[cond]];
        if (ci->op != IR_COPY) break;
        cond = ci->a;
    }
    if (cond < 0 || cond >= ctx->nv || ctx->def_cnt[cond] != 1
        || ctx->udef[cond] < 0)
        return 0;

    int cmp_i = ctx->udef[cond];
    int cmp_blk = ctx->inst_blk[cmp_i];
    if (cmp_blk < 0 || !ctx->in_loop[cmp_blk] || ctx->in_inner_loop[cmp_blk])
        return 0;
    if (!domtree_dominates(ctx->dt, cmp_blk, ctx->exit_src)) return 0;

    const IRInst *cmp = &ctx->fn->insts.data[cmp_i];
    if (cmp->is_float) return 0;
    if (cmp->op != IR_LT && cmp->op != IR_LE && cmp->op != IR_GT
        && cmp->op != IR_GE && cmp->op != IR_EQ && cmp->op != IR_NE)
        return 0;

    int cmp_w = (cmp->width == 8) ? 8 : 4;
    int cmp_uns = cmp->is_unsigned ? 1 : 0;
    IROpcode cont_op = exit_on_true ? scev_negate_cmp(cmp->op) : cmp->op;

    ScevExpr *lhs = scev_analyze_val(ctx, cmp->a, cmp_i, cmp_blk, 0);
    ScevExpr *rhs = scev_analyze_val(ctx, cmp->b, cmp_i, cmp_blk, 0);
    if (!lhs || !rhs) return 0;

    if (scev_order(lhs) == 0 && scev_order(rhs) == 1) {
        ScevExpr *tmp = lhs; lhs = rhs; rhs = tmp;
        cont_op = scev_swap_cmp(cont_op);
    }
    if (scev_order(lhs) != 1 || !scev_is_invariant(rhs)) return 0;
    if (lhs->width != cmp_w) return 0;
    if (rhs->width != cmp_w) {
        if (rhs->kind == SCEV_CONST)
            rhs = scev_mk_const(&ctx->arena, rhs->cval, cmp_w, cmp_uns);
        else
            return 0;
    }

    ScevExpr *base = lhs->a;
    ScevExpr *step = lhs->b;
    if (!base || !step || step->kind != SCEV_CONST) return 0;

    uint64_t umask = scev_umask(cmp_w);
    int64_t s = scev_sext_i64((uint64_t)step->cval, cmp_w);
    if (s == 0) return 0;

    int64_t smin = (cmp_w == 8) ? (-9223372036854775807LL - 1)
                                : (-2147483647LL - 1);
    if (s == smin) return 0;

    out->width = cmp_w;
    out->cmp_uns = cmp_uns;
    out->cmp_op = cont_op;
    out->base = base;
    out->bound = rhs;

    int both_const = (base->kind == SCEV_CONST && rhs->kind == SCEV_CONST);
    uint64_t bu = both_const ? ((uint64_t)base->cval & umask) : 0;
    uint64_t ru = both_const ? ((uint64_t)rhs->cval & umask) : 0;
    int64_t bs = both_const ? scev_sext_i64(bu, cmp_w) : 0;
    int64_t rs = both_const ? scev_sext_i64(ru, cmp_w) : 0;

    /* ---- Case 1: EQ ---- */
    if (cont_op == IR_EQ) {
        if (both_const) {
            out->valid = 1;
            out->is_const = 1;
            out->const_val = (bu == ru) ? 1ULL : 0ULL;
            return 1;
        }
        out->valid = 1;
        out->is_const = 0;
        out->kind = 1;
        return 1;
    }

    /* ---- Case 2: NE ---- */
    if (cont_op == IR_NE) {
        uint64_t su = (uint64_t)s & umask;
        if ((su & 1ULL) != 0) {
            uint64_t inv = scev_modinv_odd(su) & umask;
            if (both_const) {
                uint64_t diff = (ru - bu) & umask;
                out->valid = 1;
                out->is_const = 1;
                out->const_val = (diff * inv) & umask;
                return 1;
            }
            out->valid = 1;
            out->is_const = 0;
            out->kind = 0;
            out->dir = 1;
            out->mul_factor = inv;
            return 1;
        }
        if (both_const) {
            int tz = scev_ctz64(su);
            if (tz >= cmp_w * 8) return 0;
            uint64_t diff = (ru - bu) & umask;
            uint64_t low_mask = ((uint64_t)1 << tz) - 1;
            if ((diff & low_mask) != 0) return 0;
            uint64_t odd_s = su >> tz;
            uint64_t inv = scev_modinv_odd(odd_s);
            uint64_t k = ((diff >> tz) * inv) & (umask >> tz);
            out->valid = 1;
            out->is_const = 1;
            out->const_val = k;
            return 1;
        }
        return 0;
    }

    /* With -faggressive-loop-optimizations (and without -fwrapv), C signed
     * integer overflow on the loop IV update is UB, so a signed IV with a
     * non-constant symbolic bound cannot wrap past INT_MAX/INT_MIN on the
     * latch increment.  Constant bounds still use exact headroom checks so
     * guaranteed-overflowing bounds like i <= INT_MAX are not folded. */
    int agg_nsw = (!cmp_uns && !lhs->is_unsigned && (cmp_w == 4 || cmp_w == 8)
                   && rhs->kind != SCEV_CONST
                   && opt_aggressive_loop_optimizations_enabled());

    /* ---- Case 3: LT (s > 0) ---- */
    if (cont_op == IR_LT) {
        if (s <= 0) return 0;
        uint64_t abs_s = (uint64_t)s;
        if (abs_s > 1 && !agg_nsw
            && !scev_bound_has_headroom(ctx, rhs, cmp_w, cmp_uns,
                                        abs_s - 1, 1))
            return 0;
        if (both_const) {
            int cond = cmp_uns ? (bu < ru) : (bs < rs);
            out->valid = 1;
            out->is_const = 1;
            if (!cond) {
                out->const_val = 0;
            } else {
                uint64_t delta = (ru - bu) & umask;
                out->const_val = ((delta - 1) / abs_s) + 1;
            }
            return 1;
        }
        if (abs_s == 1) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 2;
            out->dir = 1;
            return 1;
        }
        if (scev_is_pow2(abs_s)) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 3;
            out->dir = 1;
            out->shift_amt = scev_ctz64(abs_s);
            return 1;
        }
        return 0;
    }

    /* ---- Case 4: LE (s > 0) ---- */
    if (cont_op == IR_LE) {
        if (s <= 0) return 0;
        uint64_t abs_s = (uint64_t)s;
        if (!agg_nsw && !scev_bound_has_headroom(ctx, rhs, cmp_w, cmp_uns, abs_s, 1))
            return 0;
        if (both_const) {
            int cond = cmp_uns ? (bu <= ru) : (bs <= rs);
            out->valid = 1;
            out->is_const = 1;
            if (!cond) {
                out->const_val = 0;
            } else {
                uint64_t delta = (ru - bu) & umask;
                out->const_val = (delta / abs_s) + 1;
            }
            return 1;
        }
        if (scev_is_pow2(abs_s)) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 4;
            out->dir = 1;
            out->shift_amt = scev_ctz64(abs_s);
            return 1;
        }
        return 0;
    }

    /* ---- Case 5: GT (s < 0) ---- */
    if (cont_op == IR_GT) {
        if (s >= 0) return 0;
        uint64_t abs_s = (uint64_t)(-s);
        if (abs_s > 1 && !agg_nsw
            && !scev_bound_has_headroom(ctx, rhs, cmp_w, cmp_uns,
                                        abs_s - 1, 0))
            return 0;
        if (both_const) {
            int cond = cmp_uns ? (bu > ru) : (bs > rs);
            out->valid = 1;
            out->is_const = 1;
            if (!cond) {
                out->const_val = 0;
            } else {
                uint64_t delta = (bu - ru) & umask;
                out->const_val = ((delta - 1) / abs_s) + 1;
            }
            return 1;
        }
        if (abs_s == 1) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 2;
            out->dir = -1;
            return 1;
        }
        if (scev_is_pow2(abs_s)) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 3;
            out->dir = -1;
            out->shift_amt = scev_ctz64(abs_s);
            return 1;
        }
        return 0;
    }

    /* ---- Case 6: GE (s < 0) ---- */
    if (cont_op == IR_GE) {
        if (s >= 0) return 0;
        uint64_t abs_s = (uint64_t)(-s);
        if (!agg_nsw && !scev_bound_has_headroom(ctx, rhs, cmp_w, cmp_uns, abs_s, 0))
            return 0;
        if (both_const) {
            int cond = cmp_uns ? (bu >= ru) : (bs >= rs);
            out->valid = 1;
            out->is_const = 1;
            if (!cond) {
                out->const_val = 0;
            } else {
                uint64_t delta = (bu - ru) & umask;
                out->const_val = (delta / abs_s) + 1;
            }
            return 1;
        }
        if (scev_is_pow2(abs_s)) {
            out->valid = 1;
            out->is_const = 0;
            out->kind = 4;
            out->dir = -1;
            out->shift_amt = scev_ctz64(abs_s);
            return 1;
        }
        return 0;
    }

    return 0;
}

/* ================================================================== */
/* Cost Model & Closed-Form Materialization                            */
/* ================================================================== */

typedef struct ScevEmitBuf {
    IRFunction *fn;
    IRInst *data;
    size_t len;
    size_t cap;
    SourceLoc loc;
} ScevEmitBuf;

static void eb_init(ScevEmitBuf *eb, IRFunction *fn, SourceLoc loc) {
    eb->fn = fn;
    eb->data = NULL;
    eb->len = 0;
    eb->cap = 0;
    eb->loc = loc;
}

static void eb_free(ScevEmitBuf *eb) {
    free(eb->data);
    eb->data = NULL;
    eb->len = eb->cap = 0;
}

static IRValue eb_push(ScevEmitBuf *eb, IROpcode op, IRValue a, IRValue b,
                       IRValue c, int64_t imm, int w, int uns) {
    IRValue dst = eb->fn->next_value_id++;
    scev_set_value_meta(eb->fn, dst, w, uns, 0);
    IRInst in = scev_make_inst(op, dst, a, b, imm, w, uns, eb->loc);
    in.c = c;
    if (eb->len >= eb->cap) {
        eb->cap = eb->cap ? eb->cap * 2 : 16;
        eb->data = xrealloc(eb->data, eb->cap * sizeof(IRInst));
    }
    eb->data[eb->len++] = in;
    return dst;
}

static void eb_push_raw(ScevEmitBuf *eb, IRInst in) {
    if (eb->len >= eb->cap) {
        eb->cap = eb->cap ? eb->cap * 2 : 16;
        eb->data = xrealloc(eb->data, eb->cap * sizeof(IRInst));
    }
    eb->data[eb->len++] = in;
}

static IRValue eb_const(ScevEmitBuf *eb, int64_t imm, int w, int uns) {
    int64_t v = scev_trunc((uint64_t)imm, w, uns);
    return eb_push(eb, IR_CONST, -1, -1, -1, v, w, uns);
}

static int scev_expr_cost(const ScevExpr *e, int niter_is_const, int depth) {
    if (!e || depth > 12) return -1;
    switch (e->kind) {
    case SCEV_CONST:
    case SCEV_INVARIANT:
        return 0;
    case SCEV_ADD_REC: {
        int c_base = scev_expr_cost(e->a, niter_is_const, depth + 1);
        if (c_base < 0) return -1;
        if (scev_order(e->b) == 0) {
            int c_step = scev_expr_cost(e->b, niter_is_const, depth + 1);
            if (c_step < 0) return -1;
            if (niter_is_const && e->a->kind == SCEV_CONST
                && e->b->kind == SCEV_CONST)
                return 0;
            return c_base + c_step + 2;
        }
        if (e->b->kind == SCEV_ADD_REC && scev_order(e->b->b) == 0) {
            int c_s0 = scev_expr_cost(e->b->a, niter_is_const, depth + 1);
            int c_s1 = scev_expr_cost(e->b->b, niter_is_const, depth + 1);
            if (c_s0 < 0 || c_s1 < 0) return -1;
            if (niter_is_const && e->a->kind == SCEV_CONST
                && e->b->a->kind == SCEV_CONST && e->b->b->kind == SCEV_CONST)
                return 0;
            return c_base + c_s0 + c_s1 + (niter_is_const ? 3 : 9);
        }
        return -1;
    }
    case SCEV_LAST_ITER: {
        int c_i = scev_expr_cost(e->a, niter_is_const, depth + 1);
        int c_e = scev_expr_cost(e->b, niter_is_const, depth + 1);
        if (c_i < 0 || c_e < 0) return -1;
        return c_i + c_e + (niter_is_const ? 0 : 3);
    }
    case SCEV_BINOP: {
        int ca = scev_expr_cost(e->a, niter_is_const, depth + 1);
        int cb = scev_expr_cost(e->b, niter_is_const, depth + 1);
        if (ca < 0 || cb < 0) return -1;
        return ca + cb + 1;
    }
    case SCEV_UNOP: {
        int ca = scev_expr_cost(e->a, niter_is_const, depth + 1);
        if (ca < 0) return -1;
        return ca + 1;
    }
    default:
        return -1;
    }
}

static uint64_t scev_tri_const(uint64_t k, int w) {
    uint64_t m = scev_umask(w);
    k &= m;
    if (k < 2) return 0;
    uint64_t km1 = (k - 1) & m;
    if (k & 1ULL) return (k * (km1 >> 1)) & m;
    return ((k >> 1) * km1) & m;
}

static IRValue eb_convert_unsigned(ScevEmitBuf *eb, IRValue val,
                                   int from_w, int to_w) {
    if (from_w == to_w) return val;
    if (to_w > from_w)
        return eb_push(eb, IR_ZEXT, val, -1, -1, 0, to_w, 1);
    return eb_push(eb, IR_TRUNC, val, -1, -1, 0, to_w, 1);
}

static IRValue eb_emit_expr(ScevEmitBuf *eb, const ScevExpr *e,
                            int k_is_const, uint64_t k_const,
                            IRValue k_val, int k_w);

static IRValue eb_emit_niter(ScevEmitBuf *eb, const ScevNiter *ni) {
    int w = ni->width;
    if (ni->is_const)
        return eb_const(eb, (int64_t)ni->const_val, w, 1);

    IRValue bv = eb_emit_expr(eb, ni->base, 1, 0, -1, w);
    IRValue rv = eb_emit_expr(eb, ni->bound, 1, 0, -1, w);

    if (ni->kind == 0) {
        IRValue diff = eb_push(eb, IR_SUB, rv, bv, -1, 0, w, 1);
        if (ni->mul_factor == 1) return diff;
        if (ni->mul_factor == scev_umask(w))
            return eb_push(eb, IR_SUB, bv, rv, -1, 0, w, 1);
        IRValue mf = eb_const(eb, (int64_t)ni->mul_factor, w, 1);
        return eb_push(eb, IR_MUL, diff, mf, -1, 0, w, 1);
    }

    if (ni->kind == 1) {
        IRValue cmp = eb_push(eb, IR_EQ, bv, rv, -1, 0, w, 0);
        if (w == 4) return cmp;
        return eb_push(eb, IR_ZEXT, cmp, -1, -1, 0, w, 1);
    }

    IRValue cond = eb_push(eb, ni->cmp_op, bv, rv, -1, 0, w, ni->cmp_uns);
    IRValue delta = (ni->dir > 0)
        ? eb_push(eb, IR_SUB, rv, bv, -1, 0, w, 1)
        : eb_push(eb, IR_SUB, bv, rv, -1, 0, w, 1);
    IRValue res = delta;
    if (ni->kind == 3) {
        IRValue one = eb_const(eb, 1, w, 1);
        IRValue dm1 = eb_push(eb, IR_SUB, delta, one, -1, 0, w, 1);
        IRValue sh = eb_const(eb, ni->shift_amt, w, 1);
        IRValue q = eb_push(eb, IR_SHR, dm1, sh, -1, 0, w, 1);
        res = eb_push(eb, IR_ADD, q, one, -1, 0, w, 1);
    } else if (ni->kind == 4) {
        IRValue one = eb_const(eb, 1, w, 1);
        IRValue q = delta;
        if (ni->shift_amt > 0) {
            IRValue sh = eb_const(eb, ni->shift_amt, w, 1);
            q = eb_push(eb, IR_SHR, delta, sh, -1, 0, w, 1);
        }
        res = eb_push(eb, IR_ADD, q, one, -1, 0, w, 1);
    }
    IRValue zero = eb_const(eb, 0, w, 1);
    return eb_push(eb, IR_SELECT, res, zero, cond, 0, w, 1);
}

static IRValue eb_emit_tri(ScevEmitBuf *eb, IRValue kv, int tw) {
    IRValue one = eb_const(eb, 1, tw, 1);
    IRValue km1 = eb_push(eb, IR_SUB, kv, one, -1, 0, tw, 1);
    IRValue odd = eb_push(eb, IR_BAND, kv, one, -1, 0, tw, 1);
    IRValue half_k = eb_push(eb, IR_SHR, kv, one, -1, 0, tw, 1);
    IRValue half_km1 = eb_push(eb, IR_SHR, km1, one, -1, 0, tw, 1);
    IRValue p1 = eb_push(eb, IR_SELECT, kv, half_k, odd, 0, tw, 1);
    IRValue p2 = eb_push(eb, IR_SELECT, half_km1, km1, odd, 0, tw, 1);
    return eb_push(eb, IR_MUL, p1, p2, -1, 0, tw, 1);
}

static IRValue eb_emit_expr(ScevEmitBuf *eb, const ScevExpr *e,
                            int k_is_const, uint64_t k_const,
                            IRValue k_val, int k_w) {
    int w = e->width;
    int uns = e->is_unsigned;
    int aw = (w < 4) ? 4 : w;

    switch (e->kind) {
    case SCEV_CONST:
        return eb_const(eb, e->cval, w, uns);
    case SCEV_INVARIANT:
        return e->val;
    case SCEV_ADD_REC: {
        if (scev_order(e->b) == 0) {
            if (k_is_const && e->a->kind == SCEV_CONST
                && e->b->kind == SCEV_CONST) {
                uint64_t res = ((uint64_t)e->a->cval
                                + k_const * (uint64_t)e->b->cval)
                               & scev_umask(w);
                return eb_const(eb, (int64_t)res, w, uns);
            }
            if (k_is_const && k_const == 0)
                return eb_emit_expr(eb, e->a, 1, 0, -1, k_w);
            IRValue bv = eb_emit_expr(eb, e->a, k_is_const, k_const, k_val, k_w);
            IRValue sv = eb_emit_expr(eb, e->b, k_is_const, k_const, k_val, k_w);
            if (w < 4) {
                bv = eb_convert_unsigned(eb, bv, w, aw);
                sv = eb_convert_unsigned(eb, sv, w, aw);
            }
            IRValue prod;
            if (k_is_const) {
                if (k_const == 1) {
                    prod = sv;
                } else {
                    IRValue kc = eb_const(eb, (int64_t)k_const, aw, 1);
                    prod = eb_push(eb, IR_MUL, kc, sv, -1, 0, aw, 1);
                }
            } else {
                IRValue kw = eb_convert_unsigned(eb, k_val, k_w, aw);
                if (e->b->kind == SCEV_CONST
                    && ((uint64_t)e->b->cval & scev_umask(aw)) == 1) {
                    prod = kw;
                } else {
                    prod = eb_push(eb, IR_MUL, kw, sv, -1, 0, aw, 1);
                }
            }
            IRValue sum = eb_push(eb, IR_ADD, bv, prod, -1, 0, aw, uns);
            if (w < 4) sum = eb_push(eb, IR_TRUNC, sum, -1, -1, 0, w, uns);
            return sum;
        }
        /* 2nd-order: base + k * s0 + tri(k) * s1 */
        if (k_is_const && e->a->kind == SCEV_CONST
            && e->b->a->kind == SCEV_CONST && e->b->b->kind == SCEV_CONST) {
            uint64_t t = scev_tri_const(k_const, k_w >= w ? k_w : w);
            uint64_t res = ((uint64_t)e->a->cval
                            + k_const * (uint64_t)e->b->a->cval
                            + t * (uint64_t)e->b->b->cval) & scev_umask(w);
            return eb_const(eb, (int64_t)res, w, uns);
        }
        if (k_is_const && k_const == 0)
            return eb_emit_expr(eb, e->a, 1, 0, -1, k_w);
        IRValue bv = eb_emit_expr(eb, e->a, k_is_const, k_const, k_val, k_w);
        IRValue s0 = eb_emit_expr(eb, e->b->a, k_is_const, k_const, k_val, k_w);
        IRValue s1 = eb_emit_expr(eb, e->b->b, k_is_const, k_const, k_val, k_w);
        if (w < 4) {
            bv = eb_convert_unsigned(eb, bv, w, aw);
            s0 = eb_convert_unsigned(eb, s0, w, aw);
            s1 = eb_convert_unsigned(eb, s1, w, aw);
        }
        int tw = (k_w > aw) ? k_w : aw;
        IRValue kv_aw, tri_aw;
        if (k_is_const) {
            kv_aw = eb_const(eb, (int64_t)k_const, aw, 1);
            tri_aw = eb_const(eb, (int64_t)scev_tri_const(k_const, tw), aw, 1);
        } else {
            kv_aw = eb_convert_unsigned(eb, k_val, k_w, aw);
            IRValue kv_tw = eb_convert_unsigned(eb, k_val, k_w, tw);
            IRValue tri_tw = eb_emit_tri(eb, kv_tw, tw);
            tri_aw = eb_convert_unsigned(eb, tri_tw, tw, aw);
        }
        IRValue t1 = eb_push(eb, IR_MUL, kv_aw, s0, -1, 0, aw, 1);
        IRValue t2 = eb_push(eb, IR_MUL, tri_aw, s1, -1, 0, aw, 1);
        IRValue sum = eb_push(eb, IR_ADD, bv, t1, -1, 0, aw, uns);
        sum = eb_push(eb, IR_ADD, sum, t2, -1, 0, aw, uns);
        if (w < 4) sum = eb_push(eb, IR_TRUNC, sum, -1, -1, 0, w, uns);
        return sum;
    }
    case SCEV_LAST_ITER: {
        if (k_is_const) {
            if (k_const == 0)
                return eb_emit_expr(eb, e->a, 1, 0, -1, k_w);
            return eb_emit_expr(eb, e->b, 1, k_const - 1, -1, k_w);
        }
        IRValue init_v = eb_emit_expr(eb, e->a, 1, 0, -1, k_w);
        IRValue one = eb_const(eb, 1, k_w, 1);
        IRValue km1 = eb_push(eb, IR_SUB, k_val, one, -1, 0, k_w, 1);
        IRValue last_v = eb_emit_expr(eb, e->b, 0, 0, km1, k_w);
        IRValue zero = eb_const(eb, 0, k_w, 1);
        IRValue gt0 = eb_push(eb, IR_NE, k_val, zero, -1, 0, k_w, 0);
        return eb_push(eb, IR_SELECT, last_v, init_v, gt0, 0, w, uns);
    }
    case SCEV_BINOP: {
        IRValue lv = eb_emit_expr(eb, e->a, k_is_const, k_const, k_val, k_w);
        IRValue rv = eb_emit_expr(eb, e->b, k_is_const, k_const, k_val, k_w);
        return eb_push(eb, e->op, lv, rv, -1, 0, w, uns);
    }
    case SCEV_UNOP: {
        IRValue av = eb_emit_expr(eb, e->a, k_is_const, k_const, k_val, k_w);
        return eb_push(eb, e->op, av, -1, -1, 0, w, uns);
    }
    default:
        return -1;
    }
}

/* ================================================================== */
/* Liveness / Escaping-Value Analysis at Exit                          */
/* ================================================================== */

static int scev_val_live_out(const ScevCtx *ctx, IRValue v, int start_blk) {
    size_t nb = ctx->cfg->num;
    scev_dfs_ensure(nb);
    char *vis = g_scev_dfs_vis;
    memset(vis, 0, nb ? nb : 1);
    int *stk = g_scev_dfs_stk;
    size_t sp = 0;
    vis[start_blk] = 1;
    stk[sp++] = start_blk;
    int live = 0;
    while (sp > 0 && !live) {
        int b = stk[--sp];
        const CFGBlock *cb = &ctx->cfg->blocks[b];
        int killed = 0;
        for (size_t i = cb->start; i < cb->end; i++) {
            const IRInst *in = &ctx->fn->insts.data[i];
            if (scev_inst_uses_val(in, v)) { live = 1; break; }
            if (scev_inst_defines_val(in, v)) { killed = 1; break; }
        }
        if (live || killed) continue;
        for (size_t s = 0; s < cb->num_succs; s++) {
            int nx = cb->succs[s];
            if (nx < 0 || (size_t)nx >= nb || vis[nx]) continue;
            vis[nx] = 1;
            stk[sp++] = nx;
        }
    }
    return live;
}

static int scev_val_used_outside_dom(const ScevCtx *ctx, IRValue v,
                                     int start_blk) {
    size_t nb = ctx->cfg->num;
    scev_dfs_ensure(nb);
    char *vis = g_scev_dfs_vis;
    memset(vis, 0, nb ? nb : 1);
    int *stk = g_scev_dfs_stk;
    size_t sp = 0;
    vis[start_blk] = 1;
    stk[sp++] = start_blk;
    int found = 0;
    while (sp > 0 && !found) {
        int b = stk[--sp];
        const CFGBlock *cb = &ctx->cfg->blocks[b];
        int killed = 0;
        int is_dom = domtree_dominates(ctx->dt, start_blk, b);
        for (size_t i = cb->start; i < cb->end; i++) {
            const IRInst *in = &ctx->fn->insts.data[i];
            if (scev_inst_uses_val(in, v)) {
                if (!is_dom) { found = 1; break; }
            }
            if (scev_inst_defines_val(in, v)) { killed = 1; break; }
        }
        if (found || killed) continue;
        for (size_t s = 0; s < cb->num_succs; s++) {
            int nx = cb->succs[s];
            if (nx < 0 || (size_t)nx >= nb || vis[nx]) continue;
            vis[nx] = 1;
            stk[sp++] = nx;
        }
    }
    return found;
}

/* ================================================================== */
/* Natural Loop Discovery & Main Pass                                  */
/* ================================================================== */

typedef struct ScevLoop {
    int header;
    int latch;
    int nblocks;
    char *in_loop;
} ScevLoop;

static void scev_ensure_next_label_id(IRFunction *fn) {
    int mx = fn->next_label_id;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_LABEL
            && (int)fn->insts.data[i].imm + 1 > mx)
            mx = (int)fn->insts.data[i].imm + 1;
    }
    fn->next_label_id = mx;
}

static void scev_insert_insts(IRFunction *fn, size_t at,
                              const IRInst *src, size_t n) {
    if (n == 0) return;
    if (at > fn->insts.len) at = fn->insts.len;
    if (fn->insts.len + n > fn->insts.cap) {
        size_t ncap = fn->insts.cap ? fn->insts.cap * 2 : 32;
        while (ncap < fn->insts.len + n) ncap *= 2;
        fn->insts.cap = ncap;
        fn->insts.data = xrealloc(fn->insts.data, ncap * sizeof(IRInst));
    }
    if (at < fn->insts.len) {
        memmove(&fn->insts.data[at + n], &fn->insts.data[at],
                (fn->insts.len - at) * sizeof(IRInst));
    }
    memcpy(&fn->insts.data[at], src, n * sizeof(IRInst));
    fn->insts.len += n;
}

static int scev_has_nonconst_addrec_base(const ScevExpr *e, int depth) {
    if (!e || depth > 16) return 0;
    if (e->kind == SCEV_ADD_REC) {
        if (e->a && e->a->kind != SCEV_CONST) return 1;
        return scev_has_nonconst_addrec_base(e->b, depth + 1);
    }
    if (e->kind == SCEV_BINOP || e->kind == SCEV_LAST_ITER)
        return scev_has_nonconst_addrec_base(e->a, depth + 1)
            || scev_has_nonconst_addrec_base(e->b, depth + 1);
    if (e->kind == SCEV_UNOP)
        return scev_has_nonconst_addrec_base(e->a, depth + 1);
    return 0;
}

int scev_cprop(IRFunction *fn) {
    int nv = fn->next_value_id;
    if (nv <= 0 || fn->insts.len < 6 || scev_fn_has_nonlocal_cf(fn))
        return 0;

    scev_ensure_next_label_id(fn);

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    if (cfg.num < 2) { cfg_free(&cfg); return 0; }

    DomTree dt;
    domtree_build_idom(&dt, &cfg);

    static int     *g_sc_inst_blk;
    static size_t   g_sc_ni_cap;
    static int     *g_sc_def_cnt;
    static int     *g_sc_udef;
    static char    *g_sc_is_const;
    static int64_t *g_sc_cval;
    static int     *g_sc_loop_def_cnt;
    static int     *g_sc_loop_udef;
    static int     *g_sc_out_def_cnt;
    static int     *g_sc_out_udef;
    static char    *g_sc_visiting;
    static int      g_sc_nv_cap;
    static int     *g_sc_latch_cnt;
    static int     *g_sc_latch_of;
    static int     *g_sc_stk;
    static char    *g_sc_in_inner;
    static size_t   g_sc_nb_cap;

    if (fn->insts.len > g_sc_ni_cap) {
        size_t nc = g_sc_ni_cap ? g_sc_ni_cap * 2 : 512;
        while (nc < fn->insts.len) nc *= 2;
        g_sc_inst_blk = xrealloc(g_sc_inst_blk, nc * sizeof(int));
        g_sc_ni_cap = nc;
    }
    if (nv > g_sc_nv_cap) {
        int nc = g_sc_nv_cap ? g_sc_nv_cap * 2 : 256;
        while (nc < nv) nc *= 2;
        g_sc_def_cnt      = xrealloc(g_sc_def_cnt, (size_t)nc * sizeof(int));
        g_sc_udef         = xrealloc(g_sc_udef, (size_t)nc * sizeof(int));
        g_sc_is_const     = xrealloc(g_sc_is_const, (size_t)nc);
        g_sc_cval         = xrealloc(g_sc_cval, (size_t)nc * sizeof(int64_t));
        g_sc_loop_def_cnt = xrealloc(g_sc_loop_def_cnt, (size_t)nc * sizeof(int));
        g_sc_loop_udef    = xrealloc(g_sc_loop_udef, (size_t)nc * sizeof(int));
        g_sc_out_def_cnt  = xrealloc(g_sc_out_def_cnt, (size_t)nc * sizeof(int));
        g_sc_out_udef     = xrealloc(g_sc_out_udef, (size_t)nc * sizeof(int));
        g_sc_visiting     = xrealloc(g_sc_visiting, (size_t)nc);
        g_sc_nv_cap = nc;
    }
    if (cfg.num > g_sc_nb_cap) {
        size_t nc = g_sc_nb_cap ? g_sc_nb_cap * 2 : 128;
        while (nc < cfg.num) nc *= 2;
        g_sc_latch_cnt = xrealloc(g_sc_latch_cnt, nc * sizeof(int));
        g_sc_latch_of  = xrealloc(g_sc_latch_of, nc * sizeof(int));
        g_sc_stk       = xrealloc(g_sc_stk, nc * sizeof(int));
        g_sc_in_inner  = xrealloc(g_sc_in_inner, nc);
        g_sc_nb_cap = nc;
    }

    int *inst_blk = g_sc_inst_blk;
    memset(inst_blk, -1, fn->insts.len * sizeof(int));
    for (size_t b = 0; b < cfg.num; b++)
        for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++)
            inst_blk[i] = (int)b;

    int *def_cnt = g_sc_def_cnt;
    int *udef = g_sc_udef;
    char *is_const = g_sc_is_const;
    int64_t *cval = g_sc_cval;
    memset(def_cnt, 0, (size_t)nv * sizeof(int));
    for (int v = 0; v < nv; v++) { udef[v] = -1; is_const[v] = 0; cval[v] = 0; }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
            || in->op == IR_BR_TABLE || in->op == IR_RETURN
            || in->op == IR_STORE || in->op == IR_STORE_PTR
            || in->op == IR_DBG_VALUE || in->op == IR_JMP_PTR
            || in->op == IR_LONGJMP || in->op == IR_STACK_RESTORE
            || scev_op_vec_store(in->op))
            continue;
        if (in->dst >= 0 && in->dst < nv) {
            def_cnt[in->dst]++;
            udef[in->dst] = (def_cnt[in->dst] == 1) ? (int)i : -1;
        }
        if ((in->op == IR_ADDO || in->op == IR_SUBO || in->op == IR_MULO)
            && in->c >= 0 && in->c < nv) {
            def_cnt[in->c]++;
            udef[in->c] = (def_cnt[in->c] == 1) ? (int)i : -1;
        }
        if (in->op == IR_CALL) {
            if (in->c >= 0 && in->c < nv) {
                def_cnt[in->c]++;
                udef[in->c] = (def_cnt[in->c] == 1) ? (int)i : -1;
            }
            if (in->d >= 0 && in->d < nv) {
                def_cnt[in->d]++;
                udef[in->d] = (def_cnt[in->d] == 1) ? (int)i : -1;
            }
        }
    }
    for (int v = 0; v < nv; v++) {
        if (def_cnt[v] == 1 && udef[v] >= 0) {
            const IRInst *in = &fn->insts.data[udef[v]];
            if (in->op == IR_CONST && !in->is_float) {
                is_const[v] = 1;
                cval[v] = in->imm;
            }
        }
    }

    int *latch_cnt = g_sc_latch_cnt;
    int *latch_of = g_sc_latch_of;
    memset(latch_cnt, 0, cfg.num * sizeof(int));
    memset(latch_of, -1, cfg.num * sizeof(int));

    for (size_t b = 0; b < cfg.num; b++) {
        const CFGBlock *cb = &cfg.blocks[b];
        for (size_t s = 0; s < cb->num_succs; s++) {
            int h = cb->succs[s];
            if (h < 0 || (size_t)h >= cfg.num) continue;
            if (domtree_dominates(&dt, h, (int)b)) {
                latch_cnt[h]++;
                latch_of[h] = (int)b;
            }
        }
    }

    ScevLoop *loops = NULL;
    int nloops = 0, lcap = 0;
    int *stk = g_sc_stk;
    for (size_t h = 0; h < cfg.num; h++) {
        if (latch_cnt[h] != 1) continue;
        int latch = latch_of[h];
        char *inl = xmalloc(cfg.num);
        memset(inl, 0, cfg.num);
        inl[h] = 1;
        int nblk = 1;
        size_t sp = 0;
        if (!inl[latch]) {
            inl[latch] = 1;
            nblk++;
            stk[sp++] = latch;
        }
        int reducible = 1;
        while (sp > 0 && reducible) {
            int cur = stk[--sp];
            const CFGBlock *cb = &cfg.blocks[cur];
            for (size_t p = 0; p < cb->num_preds; p++) {
                int pr = cb->preds[p];
                if (pr < 0 || (size_t)pr >= cfg.num) continue;
                if (inl[pr]) continue;
                if (!domtree_dominates(&dt, (int)h, pr)) {
                    reducible = 0;
                    break;
                }
                inl[pr] = 1;
                nblk++;
                stk[sp++] = pr;
            }
        }
        if (!reducible) { free(inl); continue; }
        if (nloops >= lcap) {
            lcap = lcap ? lcap * 2 : 8;
            loops = xrealloc(loops, (size_t)lcap * sizeof(ScevLoop));
        }
        loops[nloops].header = (int)h;
        loops[nloops].latch = latch;
        loops[nloops].nblocks = nblk;
        loops[nloops].in_loop = inl;
        nloops++;
    }
    /* stk, latch_cnt, latch_of are reusable scratch */

    /* Sort loops innermost-first (ascending nblocks). */
    for (int i = 1; i < nloops; i++) {
        ScevLoop key = loops[i];
        int j = i - 1;
        while (j >= 0 && loops[j].nblocks > key.nblocks) {
            loops[j + 1] = loops[j];
            j--;
        }
        loops[j + 1] = key;
    }

    int *loop_def_cnt = g_sc_loop_def_cnt;
    int *loop_udef = g_sc_loop_udef;
    int *out_def_cnt = g_sc_out_def_cnt;
    int *out_udef = g_sc_out_udef;
    char *in_inner = g_sc_in_inner;
    char *visiting = g_sc_visiting;

    int changed = 0;
    for (int li = 0; li < nloops && !changed; li++) {
        int header = loops[li].header;
        int latch = loops[li].latch;
        char *inl = loops[li].in_loop;

        int exit_src = -1, exit_dst = -1, nexit = 0;
        for (size_t b = 0; b < cfg.num; b++) {
            if (!inl[b]) continue;
            const CFGBlock *cb = &cfg.blocks[b];
            for (size_t s = 0; s < cb->num_succs; s++) {
                int nx = cb->succs[s];
                if (nx >= 0 && (size_t)nx < cfg.num && !inl[nx]) {
                    exit_src = (int)b;
                    exit_dst = nx;
                    nexit++;
                }
            }
        }
        if (nexit != 1 || exit_src < 0 || exit_dst < 0) continue;
        /* exit_src must dominate latch so no back-edge path bypasses the exit
         * condition (e.g. short-circuit || in while (a || b)). */
        if (!domtree_dominates(&dt, exit_src, latch)) continue;

        int exit_cbr_i = -1;
        for (size_t i = cfg.blocks[exit_src].end;
             i-- > cfg.blocks[exit_src].start; ) {
            if (fn->insts.data[i].op == IR_CBR) {
                exit_cbr_i = (int)i;
                break;
            }
        }
        if (exit_cbr_i < 0) continue;

        memset(in_inner, 0, cfg.num);
        for (int lj = 0; lj < nloops; lj++) {
            if (lj == li) continue;
            if (loops[lj].header != header && inl[loops[lj].header]) {
                for (size_t b = 0; b < cfg.num; b++)
                    if (loops[lj].in_loop[b]) in_inner[b] = 1;
            }
        }
        if (in_inner[exit_src]) continue;

        memset(loop_def_cnt, 0, (size_t)nv * sizeof(int));
        memset(out_def_cnt, 0, (size_t)nv * sizeof(int));
        for (int v = 0; v < nv; v++) { loop_udef[v] = -1; out_udef[v] = -1; }
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            int b = inst_blk[i];
            if (b < 0) continue;
            if (in->op == IR_LABEL || in->op == IR_BR || in->op == IR_CBR
                || in->op == IR_BR_TABLE || in->op == IR_RETURN
                || in->op == IR_STORE || in->op == IR_STORE_PTR
                || in->op == IR_DBG_VALUE || in->op == IR_JMP_PTR
                || in->op == IR_LONGJMP || in->op == IR_STACK_RESTORE
                || scev_op_vec_store(in->op))
                continue;
            IRValue defs[3];
            int nd = 0;
            if (in->dst >= 0 && in->dst < nv) defs[nd++] = in->dst;
            if ((in->op == IR_ADDO || in->op == IR_SUBO || in->op == IR_MULO
                 || in->op == IR_CALL) && in->c >= 0 && in->c < nv)
                defs[nd++] = in->c;
            if (in->op == IR_CALL && in->d >= 0 && in->d < nv)
                defs[nd++] = in->d;
            for (int k = 0; k < nd; k++) {
                IRValue dv = defs[k];
                if (inl[b]) {
                    loop_def_cnt[dv]++;
                    loop_udef[dv] = (loop_def_cnt[dv] == 1) ? (int)i : -1;
                } else {
                    out_def_cnt[dv]++;
                    out_udef[dv] = (out_def_cnt[dv] == 1) ? (int)i : -1;
                }
            }
        }

        ScevCtx ctx;
        ctx.fn = fn;
        ctx.cfg = &cfg;
        ctx.dt = &dt;
        ctx.nv = nv;
        ctx.inst_blk = inst_blk;
        ctx.def_cnt = def_cnt;
        ctx.udef = udef;
        ctx.is_const = is_const;
        ctx.cval = cval;
        ctx.header = header;
        ctx.latch = latch;
        ctx.exit_src = exit_src;
        ctx.exit_dst = exit_dst;
        ctx.exit_cbr_i = exit_cbr_i;
        ctx.in_loop = inl;
        ctx.in_inner_loop = in_inner;
        ctx.loop_def_cnt = loop_def_cnt;
        ctx.loop_udef = loop_udef;
        ctx.out_def_cnt = out_def_cnt;
        ctx.out_udef = out_udef;
        ctx.visiting = visiting;
        memset(visiting, 0, (size_t)nv);
        arena_init(&ctx.arena);

        ScevNiter niter;
        if (!scev_compute_niter(&ctx, &niter)) {
            arena_free(&ctx.arena);
            continue;
        }
        /* Keep short constant-bound loops (< 8 iterations) rolled, matching
         * opt_loop_unroll2's cutoff so line breakpoints hit each iteration
         * identically with and without -g. */
        if (niter.is_const && niter.const_val < 8) {
            arena_free(&ctx.arena);
            continue;
        }

        IRValue *esc_vals = NULL;
        ScevExpr **esc_exprs = NULL;
        int n_esc = 0, n_rep = 0, esc_cap = 0;

        for (int v = 0; v < nv; v++) {
            if (loop_def_cnt[v] == 0) continue;
            if (!scev_val_live_out(&ctx, v, exit_dst)) continue;
            n_esc++;

            ScevExpr *ex = scev_analyze_val(&ctx, v, exit_cbr_i, exit_src, 0);
            if (!ex) continue;
            int cost = scev_expr_cost(ex, niter.is_const, 0);
            if (cost < 0 || cost > 16) continue;

            if (n_rep >= esc_cap) {
                esc_cap = esc_cap ? esc_cap * 2 : 8;
                esc_vals = xrealloc(esc_vals, (size_t)esc_cap * sizeof(IRValue));
                esc_exprs = xrealloc(esc_exprs,
                                     (size_t)esc_cap * sizeof(ScevExpr *));
            }
            esc_vals[n_rep] = v;
            esc_exprs[n_rep] = ex;
            n_rep++;
        }

        /* For non-eliminable loops with non-constant trip counts, rewriting
         * an escaping recurrence whose base is a non-constant runtime value
         * (e.g. a pointer IV w_init + n*8) forces the base to stay live
         * across the loop (causing spills) and adds exit-path recomputation
         * without enabling loop deletion or countdown conversion. */
        int loop_pure = 1;
        for (size_t b = 0; b < cfg.num && loop_pure; b++) {
            if (!inl[b]) continue;
            for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++) {
                if (!scev_inst_safe_to_delete_loop(&fn->insts.data[i])) {
                    loop_pure = 0;
                    break;
                }
            }
        }
        int loop_eliminable = (loop_pure && n_rep == n_esc && header > 0
            && cfg.blocks[header].start < cfg.blocks[header].end
            && fn->insts.data[cfg.blocks[header].start].op == IR_LABEL
            && cfg.blocks[exit_dst].label >= 0);
        if (!loop_eliminable && !niter.is_const && n_rep > 0) {
            int keep = 0;
            for (int r = 0; r < n_rep; r++) {
                if (!scev_has_nonconst_addrec_base(esc_exprs[r], 0)) {
                    esc_vals[keep] = esc_vals[r];
                    esc_exprs[keep] = esc_exprs[r];
                    keep++;
                }
            }
            n_rep = keep;
        }

        /* ---- Phase A: Final-value replacement for escaping values ---- */
        if (n_rep > 0) {
            ScevEmitBuf eb;
            eb_init(&eb, fn, fn->insts.data[exit_cbr_i].loc);

            IRValue niter_val = -1;
            if (!niter.is_const)
                niter_val = eb_emit_niter(&eb, &niter);

            IRValue *closed_vals = xmalloc((size_t)n_rep * sizeof(IRValue));
            for (int r = 0; r < n_rep; r++) {
                closed_vals[r] = eb_emit_expr(&eb, esc_exprs[r],
                                              niter.is_const, niter.const_val,
                                              niter_val, niter.width);
            }

            if (cfg.blocks[exit_dst].num_preds == 1) {
                size_t ins = cfg.blocks[exit_dst].start;
                if (ins < fn->insts.len && fn->insts.data[ins].op == IR_LABEL)
                    ins++;

                char *need_copy = xmalloc((size_t)n_rep);
                char *redef_in = xmalloc(cfg.num);
                int *bfs = xmalloc(cfg.num * sizeof(int));
                for (int r = 0; r < n_rep; r++) {
                    IRValue old_v = esc_vals[r];
                    IRValue new_v = closed_vals[r];
                    need_copy[r] = (char)scev_val_used_outside_dom(&ctx,
                                                                   old_v,
                                                                   exit_dst);
                    /* Find every block dominated by exit_dst whose entry can be
                     * reached from a redefinition of old_v inside dom(exit_dst)
                     * (e.g. an epilogue loop backedge reusing the same phi
                     * value, or a merge after a conditional redef).  We must
                     * not replace uses of old_v in those blocks; instead we
                     * emit old_v = COPY closed_vals[r] at ins. */
                    memset(redef_in, 0, cfg.num);
                    size_t qh = 0, qt = 0;
                    for (size_t b = 0; b < cfg.num; b++) {
                        if (!domtree_dominates(&dt, exit_dst, (int)b)) continue;
                        size_t bs = (b == (size_t)exit_dst) ? ins : cfg.blocks[b].start;
                        size_t be = cfg.blocks[b].end;
                        int defs_here = 0;
                        for (size_t i = bs; i < be; i++) {
                            if (scev_inst_defines_val(&fn->insts.data[i], old_v)) {
                                defs_here = 1;
                                break;
                            }
                        }
                        if (!defs_here) continue;
                        const CFGBlock *cb = &cfg.blocks[b];
                        for (size_t s = 0; s < cb->num_succs; s++) {
                            int nx = cb->succs[s];
                            if (nx >= 0 && (size_t)nx < cfg.num && nx != exit_dst
                                && domtree_dominates(&dt, exit_dst, nx)
                                && !redef_in[nx]) {
                                redef_in[nx] = 1;
                                bfs[qt++] = nx;
                            }
                        }
                    }
                    while (qh < qt) {
                        int cur = bfs[qh++];
                        const CFGBlock *cb = &cfg.blocks[cur];
                        for (size_t s = 0; s < cb->num_succs; s++) {
                            int nx = cb->succs[s];
                            if (nx >= 0 && (size_t)nx < cfg.num && nx != exit_dst
                                && domtree_dominates(&dt, exit_dst, nx)
                                && !redef_in[nx]) {
                                redef_in[nx] = 1;
                                bfs[qt++] = nx;
                            }
                        }
                    }
                    for (size_t b = 0; b < cfg.num; b++) {
                        if (!domtree_dominates(&dt, exit_dst, (int)b)) continue;
                        size_t bs = cfg.blocks[b].start;
                        size_t be = cfg.blocks[b].end;
                        if (redef_in[b]) {
                            if (!need_copy[r]) {
                                for (size_t i = bs; i < be; i++) {
                                    const IRInst *in = &fn->insts.data[i];
                                    if (scev_inst_uses_val(in, old_v)) {
                                        need_copy[r] = 1;
                                        break;
                                    }
                                    if (scev_inst_defines_val(in, old_v)) break;
                                }
                            }
                            continue;
                        }
                        for (size_t i = bs; i < be; i++) {
                            if (b == (size_t)exit_dst && i < ins) continue;
                            IRInst *in = &fn->insts.data[i];
                            scev_replace_use(in, old_v, new_v);
                            if (scev_inst_defines_val(in, old_v)) break;
                        }
                    }
                }
                free(bfs);
                free(redef_in);

                for (int r = 0; r < n_rep; r++) {
                    if (need_copy[r]) {
                        int rw = scev_val_width(fn, esc_vals[r]);
                        int runs = scev_val_unsigned(fn, esc_vals[r]);
                        IRInst cp = scev_make_inst(IR_COPY, esc_vals[r],
                                                   closed_vals[r], -1, 0,
                                                   rw, runs, eb.loc);
                        eb_push_raw(&eb, cp);
                    }
                }

                scev_insert_insts(fn, ins, eb.data, eb.len);
                free(need_copy);
                changed = 1;
            } else {
                int exit_lbl = cfg.blocks[exit_dst].label;
                if (exit_lbl >= 0) {
                    int tramp_lbl = fn->next_label_id++;
                    IRInst *cbr = &fn->insts.data[exit_cbr_i];
                    if ((int)cbr->imm == exit_lbl) cbr->imm = tramp_lbl;
                    else if (cbr->b == exit_lbl) cbr->b = tramp_lbl;

                    ScevEmitBuf tb;
                    eb_init(&tb, fn, eb.loc);
                    eb_push_raw(&tb, scev_make_inst(IR_LABEL, -1, -1, -1,
                                                    tramp_lbl, 0, 0, eb.loc));
                    for (size_t k = 0; k < eb.len; k++)
                        eb_push_raw(&tb, eb.data[k]);
                    for (int r = 0; r < n_rep; r++) {
                        int rw = scev_val_width(fn, esc_vals[r]);
                        int runs = scev_val_unsigned(fn, esc_vals[r]);
                        eb_push_raw(&tb, scev_make_inst(IR_COPY, esc_vals[r],
                                                        closed_vals[r], -1, 0,
                                                        rw, runs, eb.loc));
                    }
                    eb_push_raw(&tb, scev_make_inst(IR_BR, -1, -1, -1,
                                                    exit_lbl, 0, 0, eb.loc));
                    scev_insert_insts(fn, fn->insts.len, tb.data, tb.len);
                    eb_free(&tb);
                    changed = 1;
                }
            }

            free(closed_vals);
            eb_free(&eb);
        }

        /* ---- Phase B: Dead finite side-effect-free loop elimination ---- */
        if (!changed && n_esc == 0 && header > 0
            && cfg.blocks[header].start < cfg.blocks[header].end
            && fn->insts.data[cfg.blocks[header].start].op == IR_LABEL
            && cfg.blocks[exit_dst].label >= 0) {
            int pure = 1;
            for (size_t b = 0; b < cfg.num && pure; b++) {
                if (!inl[b]) continue;
                for (size_t i = cfg.blocks[b].start; i < cfg.blocks[b].end; i++) {
                    if (!scev_inst_safe_to_delete_loop(&fn->insts.data[i])) {
                        pure = 0;
                        break;
                    }
                }
            }
            if (pure) {
                size_t hs = cfg.blocks[header].start;
                size_t he = cfg.blocks[header].end;
                SourceLoc hloc = fn->insts.data[hs].loc;
                IRInst br = scev_make_inst(IR_BR, -1, -1, -1,
                                           cfg.blocks[exit_dst].label,
                                           0, 0, hloc);
                if (he > hs + 1) {
                    fn->insts.data[hs + 1] = br;
                    size_t drop = he - (hs + 2);
                    if (drop > 0) {
                        memmove(&fn->insts.data[hs + 2], &fn->insts.data[he],
                                (fn->insts.len - he) * sizeof(IRInst));
                        fn->insts.len -= drop;
                    }
                } else {
                    scev_insert_insts(fn, he, &br, 1);
                }
                changed = 1;
            }
        }

        free(esc_vals);
        free(esc_exprs);
        arena_free(&ctx.arena);
    }

    for (int i = 0; i < nloops; i++) free(loops[i].in_loop);
    free(loops);
    /* scratch arrays are reused across calls */
    domtree_free(&dt);
    cfg_free(&cfg);
    return changed;
}
