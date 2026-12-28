#include "fakecc/pta.h"
#include "fakecc/opt.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Bitset helpers                                                      */
/* ------------------------------------------------------------------ */

static void ps_zero(PtaSet *s, int nw) {
    for (int i = 0; i < nw; i++) s->w[i] = 0;
}

static int ps_is_empty(const PtaSet *s, int nw) {
    for (int i = 0; i < nw; i++)
        if (s->w[i]) return 0;
    return 1;
}

static int ps_has(const PtaSet *s, int bit) {
    return (s->w[bit >> 6] & ((uint64_t)1 << (bit & 63))) != 0;
}

static int ps_set_bit(PtaSet *s, int bit) {
    uint64_t m = (uint64_t)1 << (bit & 63);
    uint64_t old = s->w[bit >> 6];
    s->w[bit >> 6] = old | m;
    return (old & m) == 0;
}

static int ps_union(PtaSet *dst, const PtaSet *src, int nw) {
    int ch = 0;
    for (int i = 0; i < nw; i++) {
        uint64_t n = dst->w[i] | src->w[i];
        if (n != dst->w[i]) {
            dst->w[i] = n;
            ch = 1;
        }
    }
    return ch;
}

static int ps_intersects(const PtaSet *a, const PtaSet *b, int nw) {
    for (int i = 0; i < nw; i++)
        if (a->w[i] & b->w[i]) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Library call / special opcode classifiers                           */
/* ------------------------------------------------------------------ */

static const char *pta_strip_builtin(const char *n) {
    if (n && strncmp(n, "__builtin_", 10) == 0) return n + 10;
    return n;
}

static int pta_is_pure_bit_builtin(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = in->call_name;
    if (strncmp(n, "__builtin_", 10) != 0) return 0;
    n += 10;
    return strcmp(n, "clz") == 0 || strcmp(n, "clzl") == 0 || strcmp(n, "clzll") == 0
        || strcmp(n, "ctz") == 0 || strcmp(n, "ctzl") == 0 || strcmp(n, "ctzll") == 0
        || strcmp(n, "popcount") == 0 || strcmp(n, "popcountl") == 0 || strcmp(n, "popcountll") == 0
        || strcmp(n, "bswap16") == 0 || strcmp(n, "bswap32") == 0 || strcmp(n, "bswap64") == 0
        || strcmp(n, "ffs") == 0 || strcmp(n, "ffsl") == 0 || strcmp(n, "ffsll") == 0
        || strcmp(n, "parity") == 0 || strcmp(n, "parityl") == 0 || strcmp(n, "parityll") == 0
        || strcmp(n, "clrsb") == 0 || strcmp(n, "clrsbl") == 0 || strcmp(n, "clrsbll") == 0
        || strcmp(n, "expect") == 0 || strcmp(n, "expect_with_probability") == 0
        || strcmp(n, "unpredictable") == 0 || strcmp(n, "constant_p") == 0
        || strcmp(n, "fabs") == 0 || strcmp(n, "fabsf") == 0 || strcmp(n, "fabsl") == 0
        || strcmp(n, "copysign") == 0 || strcmp(n, "copysignf") == 0
        || strcmp(n, "isnan") == 0 || strcmp(n, "isinf") == 0 || strcmp(n, "isfinite") == 0;
}

static int pta_is_fresh_alloc_call(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = pta_strip_builtin(in->call_name);
    /* Note: realloc is deliberately excluded — it may return its input
     * pointer and therefore may alias its first argument. */
    return strcmp(n, "malloc") == 0
        || strcmp(n, "calloc") == 0
        || strcmp(n, "strdup") == 0
        || strcmp(n, "strndup") == 0
        || strcmp(n, "aligned_alloc") == 0
        || strcmp(n, "memalign") == 0
        || strcmp(n, "valloc") == 0
        || strcmp(n, "pvalloc") == 0;
}

static int pta_is_free_call(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = pta_strip_builtin(in->call_name);
    return strcmp(n, "free") == 0 || strcmp(n, "cfree") == 0;
}

static int pta_is_memcpy_call(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = pta_strip_builtin(in->call_name);
    return strcmp(n, "memcpy") == 0 || strcmp(n, "memmove") == 0;
}

static int pta_is_memset_call(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = pta_strip_builtin(in->call_name);
    return strcmp(n, "memset") == 0;
}

/* Returns: 0 = not readonly libcall, 1 = reads arg0 only (int ret),
 * 2 = reads arg0 & arg1 (int ret), 3 = reads arg0 (returns ptr into arg0),
 * 4 = reads arg0 & arg1 (returns ptr into arg0). */
static int pta_readonly_libcall_kind(const IRInst *in) {
    if (!in || in->op != IR_CALL || !in->call_name || in->call_callee >= 0)
        return 0;
    const char *n = pta_strip_builtin(in->call_name);
    if (strcmp(n, "strlen") == 0 || strcmp(n, "strnlen") == 0) return 1;
    if (strcmp(n, "memcmp") == 0 || strcmp(n, "bcmp") == 0
        || strcmp(n, "strcmp") == 0 || strcmp(n, "strncmp") == 0) return 2;
    if (strcmp(n, "memchr") == 0 || strcmp(n, "strchr") == 0
        || strcmp(n, "strrchr") == 0) return 3;
    if (strcmp(n, "strstr") == 0) return 4;
    return 0;
}

static int pta_is_setjmp_name(const char *n) {
    if (!n) return 0;
    return strcmp(n, "setjmp") == 0 || strcmp(n, "_setjmp") == 0
        || strcmp(n, "sigsetjmp") == 0 || strcmp(n, "__sigsetjmp") == 0;
}

/* Module-level name index for pta_global_distinct_ok: alias names and
 * alias targets map to "aliased", global names to their first index.
 * Built once per (module, table sizes) instead of rescanning the alias and
 * global tables for every global address in every function. */
extern unsigned long fakecc_compile_epoch;
static unsigned long g_pta_nm_epoch = 0;
static const IRModule *g_pta_nm_ir = NULL;
static const void *g_pta_nm_gdata = NULL;
static const void *g_pta_nm_adata = NULL;
static size_t g_pta_nm_glen = 0, g_pta_nm_alen = 0;
static int *g_pta_nm_ht = NULL;     /* encoded: >0 global index+1, <0 alias */
static size_t g_pta_nm_cap = 0;
static const char **g_pta_nm_keys = NULL;

static uint32_t pta_nm_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 16777619u;
    }
    return h;
}

static void pta_nm_put(const char *key, int val) {
    if (!key) return;
    size_t mask = g_pta_nm_cap - 1;
    size_t slot = pta_nm_hash(key) & mask;
    while (g_pta_nm_ht[slot] != 0) {
        if (strcmp(g_pta_nm_keys[slot], key) == 0) {
            /* An alias mention dominates any global entry of the same name;
             * among globals the first index wins. */
            if (val < 0) g_pta_nm_ht[slot] = -1;
            return;
        }
        slot = (slot + 1) & mask;
    }
    g_pta_nm_ht[slot] = val;
    g_pta_nm_keys[slot] = key;
}

static void pta_nm_build(const IRModule *ir) {
    if (g_pta_nm_ir == ir && g_pta_nm_epoch == fakecc_compile_epoch && g_pta_nm_gdata == (const void *)ir->globals.data
        && g_pta_nm_adata == (const void *)ir->aliases.data
        && g_pta_nm_glen == ir->globals.len && g_pta_nm_alen == ir->aliases.len
        && g_pta_nm_ht)
        return;
    free(g_pta_nm_ht);
    free(g_pta_nm_keys);
    size_t n = ir->globals.len + 2 * ir->aliases.len;
    size_t cap = 16;
    while (cap < (n + 1) * 2) cap <<= 1;
    g_pta_nm_cap = cap;
    g_pta_nm_ht = xmalloc(cap * sizeof(int));
    g_pta_nm_keys = xmalloc(cap * sizeof(char *));
    for (size_t k = 0; k < cap; k++) { g_pta_nm_ht[k] = 0; g_pta_nm_keys[k] = NULL; }
    for (size_t i = 0; i < ir->globals.len; i++)
        pta_nm_put(ir->globals.data[i].name, (int)i + 1);
    for (size_t i = 0; i < ir->aliases.len; i++) {
        pta_nm_put(ir->aliases.data[i].name, -1);
        pta_nm_put(ir->aliases.data[i].target, -1);
    }
    g_pta_nm_ir = ir;
    g_pta_nm_epoch = fakecc_compile_epoch;
    g_pta_nm_gdata = (const void *)ir->globals.data;
    g_pta_nm_adata = (const void *)ir->aliases.data;
    g_pta_nm_glen = ir->globals.len;
    g_pta_nm_alen = ir->aliases.len;
}

static int pta_global_distinct_ok(const IRModule *ir, const char *name) {
    if (!ir || !name) return 0;
    pta_nm_build(ir);
    {
        size_t mask = g_pta_nm_cap - 1;
        size_t slot = pta_nm_hash(name) & mask;
        while (g_pta_nm_ht[slot] != 0) {
            if (strcmp(g_pta_nm_keys[slot], name) == 0) {
                int v = g_pta_nm_ht[slot];
                if (v < 0) return 0;
                return !ir->globals.data[v - 1].is_weak;
            }
            slot = (slot + 1) & mask;
        }
        return 0;
    }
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

/* ------------------------------------------------------------------ */
/* Location allocation                                                 */
/* ------------------------------------------------------------------ */

static int pta_add_loc(PtaResult *pta, PtaObjKind kind, IRValue ssa_id,
                       const char *gname) {
    if (pta->nlocs >= PTA_MAX_LOCS)
        return PTA_LOC_ANYTHING;
    int id = pta->nlocs++;
    pta->locs[id].kind = kind;
    pta->locs[id].ssa_id = ssa_id;
    pta->locs[id].gname = gname;
    return id;
}

static int pta_find_global_loc(const PtaResult *pta, const char *gname) {
    if (!gname) return -1;
    for (int i = PTA_LOC_FIRST_OBJ; i < pta->nlocs; i++) {
        if (pta->locs[i].kind == PTA_OBJ_GLOBAL && pta->locs[i].gname
            && strcmp(pta->locs[i].gname, gname) == 0)
            return i;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Constraint representation                                           */
/* ------------------------------------------------------------------ */

typedef struct { IRValue src, dst; } PtaCopyEdge;
typedef struct { IRValue ptr, val; int is_alloca; int is_const_nonzero; } PtaStoreC;
typedef struct { IRValue dst, ptr; int is_alloca; } PtaLoadC;
typedef struct { IRValue dst_ptr, src_ptr; } PtaMemcpyC;

/* ------------------------------------------------------------------ */
/* Solver                                                              */
/* ------------------------------------------------------------------ */

enum {
    PTA_MAX_NV     = 32768,
    PTA_MAX_ROUNDS = 64
};


/* Scratch / pool buffers for points-to analysis.
 *
 * pta_build runs once per alias-sensitive pass per function, and each run
 * allocated ~20 arrays.  Temporary arrays freed before pta_build returns use
 * static growable scratch.  The four arrays owned by the PtaResult live until
 * pta_free; they come from a small pool of slots so nested/overlapping
 * results still get private storage, and pta_free returns a slot to the pool.
 * Contents are always fully initialized by pta_build, as with xmalloc. */
typedef struct {
    void *p;
    size_t cap;
} PtaScratch;

static void *pta_scratch(PtaScratch *s, size_t n) {
    if (n == 0) n = 1;
    if (n > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        while (nc < n) nc *= 2;
        free(s->p);
        s->p = xmalloc(nc);
        s->cap = nc;
    }
    memset(s->p, 0, n);
    return s->p;
}

#define PTA_POOL_SLOTS 4
typedef struct {
    void *p;
    size_t cap;
    int busy;
} PtaPoolSlot;
static PtaPoolSlot g_pta_pool[4][PTA_POOL_SLOTS];

static void *pta_pool_alloc(int kind, size_t n) {
    if (n == 0) n = 1;
    for (int i = 0; i < PTA_POOL_SLOTS; i++) {
        PtaPoolSlot *sl = &g_pta_pool[kind][i];
        if (!sl->busy) {
            if (n > sl->cap) {
                size_t nc = sl->cap ? sl->cap * 2 : 256;
                while (nc < n) nc *= 2;
                free(sl->p);
                sl->p = xmalloc(nc);
                sl->cap = nc;
            }
            sl->busy = 1;
            memset(sl->p, 0, n);
            return sl->p;
        }
    }
    return xmalloc(n);
}

static void pta_pool_free(int kind, void *p) {
    if (!p) return;
    for (int i = 0; i < PTA_POOL_SLOTS; i++) {
        PtaPoolSlot *sl = &g_pta_pool[kind][i];
        if (sl->p == p && sl->busy) {
            sl->busy = 0;
            return;
        }
    }
    free(p);
}

static PtaScratch g_ps_is_plain_param;
static PtaScratch g_ps_is_const_nz;
static PtaScratch g_ps_is_concrete_ptr;
static PtaScratch g_ps_def_cnt;
static PtaScratch g_ps_inst_loc;
static PtaScratch g_ps_copy_head;
static PtaScratch g_ps_copy_next;
static PtaScratch g_ps_copy_dst;
static PtaScratch g_ps_wl;
static PtaScratch g_ps_in_wl;

void pta_build(PtaResult *pta, const IRModule *ir, const IRFunction *fn,
               PtaCalleeQueryFn callee_fn, void *callee_ctx) {
    memset(pta, 0, sizeof(*pta));
    if (!opt_pass_flag_enabled(OPT_PF_TREE_PTA)) return;
    pta->callee_fn = callee_fn;
    pta->callee_ctx = callee_ctx;
    if (!fn || fn->next_value_id <= 0 || fn->insts.len == 0) return;
    int nv = fn->next_value_id;
    if (nv > PTA_MAX_NV) return;

    /* Bail out on setjmp / longjmp: non-local control flow can re-enter
     * frames and violate intra-procedural assumptions. */
    int has_frame_addr = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_LONGJMP) return;
        if (in->op == IR_CALL && in->call_name && pta_is_setjmp_name(in->call_name))
            return;
        if (in->op == IR_FRAME_ADDR)
            has_frame_addr = 1;
    }

    pta->nv = nv;
    pta->locs = pta_pool_alloc(0, PTA_MAX_LOCS * sizeof(PtaLocInfo));
    pta->alloca_loc = pta_pool_alloc(1, (size_t)nv * sizeof(int));
    for (int i = 0; i < nv; i++) pta->alloca_loc[i] = -1;

    /* Special abstract locations 0..2. */
    pta->nlocs = 0;
    pta_add_loc(pta, PTA_OBJ_SPECIAL, -1, NULL); /* PTA_LOC_ANYTHING */
    pta_add_loc(pta, PTA_OBJ_SPECIAL, -1, NULL); /* PTA_LOC_NONLOCAL */
    pta_add_loc(pta, PTA_OBJ_SPECIAL, -1, NULL); /* PTA_LOC_ESCAPED  */

    /* Helper tags for SSA values: plain non-restrict PARAM, nonzero CONST,
     * concrete-only pointer root (for ADD(ptr, long_param) disambiguation). */
    char *is_plain_param = pta_scratch(&g_ps_is_plain_param, (size_t)nv);
    char *is_const_nz = pta_scratch(&g_ps_is_const_nz, (size_t)nv);
    char *is_concrete_ptr = pta_scratch(&g_ps_is_concrete_ptr, (size_t)nv);
    int *def_cnt = pta_scratch(&g_ps_def_cnt, (size_t)nv * sizeof(int));
    memset(is_plain_param, 0, (size_t)nv);
    memset(is_const_nz, 0, (size_t)nv);
    memset(is_concrete_ptr, 0, (size_t)nv);
    memset(def_cnt, 0, (size_t)nv * sizeof(int));

    /* Pass 1: allocate abstract locations for allocas, globals, fresh heap,
     * and restrict parameters. */
    int *inst_loc = pta_scratch(&g_ps_inst_loc, fn->insts.len * sizeof(int));
    for (size_t i = 0; i < fn->insts.len; i++) inst_loc[i] = -1;

    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst >= 0 && in->dst < nv) {
            if (!(in->op >= IR_VADD && in->op <= IR_VNARROW))
                def_cnt[in->dst]++;
        }
        if (in->op == IR_ALLOCA && in->dst >= 0 && in->dst < nv) {
            int loc = pta_add_loc(pta, PTA_OBJ_ALLOCA, in->dst, NULL);
            pta->alloca_loc[in->dst] = loc;
            inst_loc[i] = loc;
        } else if (in->op == IR_DYN_ALLOCA && in->dst >= 0 && in->dst < nv) {
            int loc = pta_add_loc(pta, PTA_OBJ_ALLOCA, in->dst, NULL);
            inst_loc[i] = loc;
            is_concrete_ptr[in->dst] = 1;
        } else if ((in->op == IR_GADDR || in->op == IR_GADDR_TLS)
                   && in->dst >= 0 && in->dst < nv && in->call_name) {
            if (pta_global_distinct_ok(ir, in->call_name)) {
                int loc = pta_find_global_loc(pta, in->call_name);
                if (loc < 0)
                    loc = pta_add_loc(pta, PTA_OBJ_GLOBAL, -1, in->call_name);
                inst_loc[i] = loc;
                is_concrete_ptr[in->dst] = 1;
            }
        } else if (in->op == IR_ADDR && in->dst >= 0 && in->dst < nv) {
            is_concrete_ptr[in->dst] = 1;
        } else if (in->op == IR_CALL && in->dst >= 0 && in->dst < nv
                   && pta_is_fresh_alloc_call(in)) {
            int loc = pta_add_loc(pta, PTA_OBJ_HEAP, in->dst, NULL);
            inst_loc[i] = loc;
            is_concrete_ptr[in->dst] = 1;
        } else if (in->op == IR_PARAM && in->dst >= 0 && in->dst < nv) {
            if (in->alloca_bytes > 8) {
                int loc = pta_add_loc(pta, PTA_OBJ_ALLOCA, in->dst, NULL);
                inst_loc[i] = loc;
                is_concrete_ptr[in->dst] = 1;
            } else if (!in->is_float && in->is_restrict) {
                int loc = pta_add_loc(pta, PTA_OBJ_RESTRICT, in->dst, NULL);
                inst_loc[i] = loc;
            } else if (!in->is_float && in->width == 8) {
                is_plain_param[in->dst] = 1;
            }
        } else if (in->op == IR_CONST && in->dst >= 0 && in->dst < nv
                   && !in->is_float && in->imm != 0) {
            is_const_nz[in->dst] = 1;
        }
    }

    /* Propagate is_concrete_ptr through single-def COPY / ADD / SUB with
     * non-param operands so (&arr + 4) + n still recognizes &arr + 4. */
    for (int pass = 0; pass < 3; pass++) {
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->dst < 0 || in->dst >= nv || def_cnt[in->dst] != 1) continue;
            if (is_concrete_ptr[in->dst]) continue;
            if ((in->op == IR_COPY || in->op == IR_SEXT || in->op == IR_ZEXT
                 || in->op == IR_TRUNC || in->op == IR_BITCAST)
                && in->a >= 0 && in->a < nv && is_concrete_ptr[in->a]) {
                is_concrete_ptr[in->dst] = 1;
            } else if (in->op == IR_SUB && !in->is_float
                       && in->a >= 0 && in->a < nv && is_concrete_ptr[in->a]) {
                is_concrete_ptr[in->dst] = 1;
            } else if (in->op == IR_ADD && !in->is_float
                       && in->a >= 0 && in->a < nv && in->b >= 0 && in->b < nv) {
                if ((is_concrete_ptr[in->a] && !is_concrete_ptr[in->b])
                    || (is_concrete_ptr[in->b] && !is_concrete_ptr[in->a]))
                    is_concrete_ptr[in->dst] = 1;
            }
        }
    }

    int nw = (pta->nlocs + 63) / 64;
    if (nw < 1) nw = 1;
    if (nw > PTA_WORDS) nw = PTA_WORDS;
    pta->nwords = nw;

    pta->pt = pta_pool_alloc(2, (size_t)nv * sizeof(PtaSet));
    pta->loc_pt = pta_pool_alloc(3, (size_t)pta->nlocs * sizeof(PtaSet));
    memset(pta->pt, 0, (size_t)nv * sizeof(PtaSet));
    memset(pta->loc_pt, 0, (size_t)pta->nlocs * sizeof(PtaSet));
    ps_zero(&pta->escaped, nw);

    /* Constraint arrays. */
    size_t cap_copy = 64, n_copy = 0;
    PtaCopyEdge *copies = xmalloc(cap_copy * sizeof(PtaCopyEdge));
    size_t cap_store = 32, n_store = 0;
    PtaStoreC *stores = xmalloc(cap_store * sizeof(PtaStoreC));
    size_t cap_load = 32, n_load = 0;
    PtaLoadC *loads = xmalloc(cap_load * sizeof(PtaLoadC));
    size_t cap_stnl = 16, n_stnl = 0;
    IRValue *stnls = xmalloc(cap_stnl * sizeof(IRValue));
    size_t cap_mc = 16, n_mc = 0;
    PtaMemcpyC *mcs = xmalloc(cap_mc * sizeof(PtaMemcpyC));
    size_t cap_esc = 32, n_esc = 0;
    IRValue *escs = xmalloc(cap_esc * sizeof(IRValue));

    #define PUSH_COPY(S, D) do { \
        if ((S) >= 0 && (S) < nv && (D) >= 0 && (D) < nv && (S) != (D)) { \
            if (n_copy >= cap_copy) { \
                cap_copy *= 2; \
                copies = xrealloc(copies, cap_copy * sizeof(PtaCopyEdge)); \
            } \
            copies[n_copy].src = (S); \
            copies[n_copy].dst = (D); \
            n_copy++; \
        } \
    } while (0)

    #define PUSH_ESC(V) do { \
        if ((V) >= 0 && (V) < nv) { \
            if (n_esc >= cap_esc) { \
                cap_esc *= 2; \
                escs = xrealloc(escs, cap_esc * sizeof(IRValue)); \
            } \
            escs[n_esc++] = (V); \
        } \
    } while (0)

    /* Pass 2: seed initial points-to sets and extract constraints. */
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        IROpcode op = in->op;

        if (op == IR_ALLOCA) {
            if (has_frame_addr && inst_loc[i] >= PTA_LOC_FIRST_OBJ)
                ps_set_bit(&pta->escaped, inst_loc[i]);
            continue;
        }
        if (op == IR_DYN_ALLOCA && in->dst >= 0 && in->dst < nv) {
            int loc = inst_loc[i] >= 0 ? inst_loc[i] : PTA_LOC_ANYTHING;
            ps_set_bit(&pta->pt[in->dst], loc);
            if (has_frame_addr && loc >= PTA_LOC_FIRST_OBJ)
                ps_set_bit(&pta->escaped, loc);
            continue;
        }
        if (op == IR_ADDR && in->dst >= 0 && in->dst < nv) {
            int loc = (in->a >= 0 && in->a < nv && pta->alloca_loc[in->a] >= 0)
                      ? pta->alloca_loc[in->a] : PTA_LOC_ANYTHING;
            ps_set_bit(&pta->pt[in->dst], loc);
            continue;
        }
        if ((op == IR_GADDR || op == IR_GADDR_TLS) && in->dst >= 0 && in->dst < nv) {
            int loc = inst_loc[i] >= 0 ? inst_loc[i] : PTA_LOC_NONLOCAL;
            ps_set_bit(&pta->pt[in->dst], loc);
            continue;
        }
        if ((op == IR_FADDR || op == IR_LADDR) && in->dst >= 0 && in->dst < nv) {
            ps_set_bit(&pta->pt[in->dst], PTA_LOC_NONLOCAL);
            continue;
        }
        if (op == IR_PARAM && in->dst >= 0 && in->dst < nv) {
            if (in->alloca_bytes > 8 && inst_loc[i] >= 0) {
                ps_set_bit(&pta->pt[in->dst], inst_loc[i]);
                ps_set_bit(&pta->loc_pt[inst_loc[i]], PTA_LOC_NONLOCAL);
            } else if (!in->is_float && in->is_restrict && inst_loc[i] >= 0) {
                ps_set_bit(&pta->pt[in->dst], inst_loc[i]);
            } else if (!in->is_float && in->width == 8) {
                ps_set_bit(&pta->pt[in->dst], PTA_LOC_NONLOCAL);
            }
            continue;
        }
        if ((op == IR_FRAME_ADDR || op == IR_RETURN_ADDR || op == IR_STACK_SAVE)
            && in->dst >= 0 && in->dst < nv) {
            ps_set_bit(&pta->pt[in->dst], PTA_LOC_ANYTHING);
            continue;
        }
        if (op == IR_COPY || op == IR_SEXT || op == IR_ZEXT
            || op == IR_TRUNC || op == IR_BITCAST) {
            PUSH_COPY(in->a, in->dst);
            continue;
        }
        if (op == IR_SELECT) {
            PUSH_COPY(in->a, in->dst);
            PUSH_COPY(in->b, in->dst);
            continue;
        }
        if (op == IR_ADD && !in->is_float) {
            int a_ok = (in->a >= 0 && in->a < nv);
            int b_ok = (in->b >= 0 && in->b < nv);
            if (a_ok && b_ok && is_concrete_ptr[in->a] && is_plain_param[in->b]) {
                PUSH_COPY(in->a, in->dst);
            } else if (a_ok && b_ok && is_concrete_ptr[in->b] && is_plain_param[in->a]) {
                PUSH_COPY(in->b, in->dst);
            } else {
                PUSH_COPY(in->a, in->dst);
                PUSH_COPY(in->b, in->dst);
            }
            continue;
        }
        if (op == IR_SUB && !in->is_float) {
            PUSH_COPY(in->a, in->dst);
            continue;
        }
        if ((op == IR_BAND || op == IR_BOR || op == IR_BXOR) && !in->is_float) {
            PUSH_COPY(in->a, in->dst);
            PUSH_COPY(in->b, in->dst);
            continue;
        }
        if (op == IR_LOAD && in->dst >= 0 && in->dst < nv && in->a >= 0 && in->a < nv) {
            if (n_load >= cap_load) {
                cap_load *= 2;
                loads = xrealloc(loads, cap_load * sizeof(PtaLoadC));
            }
            loads[n_load].dst = in->dst;
            loads[n_load].ptr = in->a;
            loads[n_load].is_alloca = 1;
            n_load++;
            continue;
        }
        if (op == IR_LOAD_PTR && in->dst >= 0 && in->dst < nv && in->a >= 0 && in->a < nv) {
            if (n_load >= cap_load) {
                cap_load *= 2;
                loads = xrealloc(loads, cap_load * sizeof(PtaLoadC));
            }
            loads[n_load].dst = in->dst;
            loads[n_load].ptr = in->a;
            loads[n_load].is_alloca = 0;
            n_load++;
            continue;
        }
        if (op == IR_STORE && in->a >= 0 && in->a < nv && in->b >= 0 && in->b < nv) {
            if (n_store >= cap_store) {
                cap_store *= 2;
                stores = xrealloc(stores, cap_store * sizeof(PtaStoreC));
            }
            stores[n_store].ptr = in->a;
            stores[n_store].val = in->b;
            stores[n_store].is_alloca = 1;
            stores[n_store].is_const_nonzero = 0;
            n_store++;
            continue;
        }
        if (op == IR_STORE_PTR && in->a >= 0 && in->a < nv && in->b >= 0 && in->b < nv) {
            if (n_store >= cap_store) {
                cap_store *= 2;
                stores = xrealloc(stores, cap_store * sizeof(PtaStoreC));
            }
            stores[n_store].ptr = in->a;
            stores[n_store].val = in->b;
            stores[n_store].is_alloca = 0;
            stores[n_store].is_const_nonzero = (def_cnt[in->a] == 1 && is_const_nz[in->a]);
            n_store++;
            continue;
        }
        if (op == IR_ASM) {
            if (in->call_args) {
                for (int k = 0; k < in->call_nargs; k++)
                    PUSH_ESC(in->call_args[k]);
            }
            if (in->dst >= 0 && in->dst < nv && !in->is_float && in->width == 8)
                ps_set_bit(&pta->pt[in->dst], PTA_LOC_ANYTHING);
            continue;
        }
        if (op == IR_CALL) {
            if (pta_is_pure_bit_builtin(in)) continue;
            if (pta_is_fresh_alloc_call(in)) {
                if (in->dst >= 0 && in->dst < nv) {
                    int loc = inst_loc[i] >= 0 ? inst_loc[i] : PTA_LOC_ANYTHING;
                    ps_set_bit(&pta->pt[in->dst], loc);
                }
                continue;
            }
            if (pta_is_free_call(in)) continue;
            if (pta_is_memcpy_call(in) && in->call_nargs >= 2 && in->call_args) {
                if (in->dst >= 0 && in->dst < nv)
                    PUSH_COPY(in->call_args[0], in->dst);
                if (in->call_args[0] >= 0 && in->call_args[0] < nv
                    && in->call_args[1] >= 0 && in->call_args[1] < nv) {
                    if (n_mc >= cap_mc) {
                        cap_mc *= 2;
                        mcs = xrealloc(mcs, cap_mc * sizeof(PtaMemcpyC));
                    }
                    mcs[n_mc].dst_ptr = in->call_args[0];
                    mcs[n_mc].src_ptr = in->call_args[1];
                    n_mc++;
                }
                continue;
            }
            if (pta_is_memset_call(in) && in->call_nargs >= 1 && in->call_args) {
                if (in->dst >= 0 && in->dst < nv)
                    PUSH_COPY(in->call_args[0], in->dst);
                continue;
            }
            int ro_kind = pta_readonly_libcall_kind(in);
            if (ro_kind != 0) {
                if ((ro_kind == 3 || ro_kind == 4) && in->dst >= 0 && in->dst < nv
                    && in->call_nargs >= 1 && in->call_args)
                    PUSH_COPY(in->call_args[0], in->dst);
                continue;
            }

            /* Query IPA modref / pure-const summary if direct non-volatile call. */
            PtaCalleeInfo ci;
            int has_ci = 0;
            if (!in->is_volatile && in->call_callee < 0 && in->call_name && callee_fn) {
                memset(&ci, 0, sizeof(ci));
                has_ci = callee_fn(callee_ctx, in->call_name, &ci);
            }

            if (has_ci && (ci.no_escape || ci.has_escape_bits)) {
                /* Per-parameter EAF/nocapture escape summary from -fipa-modref:
                 * only arguments whose formal parameter may escape or be returned
                 * are marked escaped (or copied to the return value). */
                if (in->call_args && !ci.no_escape) {
                    for (int k = 0; k < in->call_nargs; k++) {
                        if (k >= 32 || (ci.escape_param_bits & (1u << k)))
                            PUSH_ESC(in->call_args[k]);
                    }
                }
                if (in->dst >= 0 && in->dst < nv && !in->is_float && in->width == 8) {
                    ps_set_bit(&pta->pt[in->dst], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->dst], PTA_LOC_ESCAPED);
                    if (in->call_args) {
                        for (int k = 0; k < in->call_nargs; k++) {
                            if (ci.no_escape
                                || k >= 32
                                || (ci.escape_param_bits & (1u << k)))
                                PUSH_COPY(in->call_args[k], in->dst);
                        }
                    }
                }
                if (in->b >= 0 && in->b < nv) {
                    ps_set_bit(&pta->pt[in->b], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->b], PTA_LOC_ESCAPED);
                }
                if (in->c >= 0 && in->c < nv) {
                    ps_set_bit(&pta->pt[in->c], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->c], PTA_LOC_ESCAPED);
                }
                if (in->d >= 0 && in->d < nv) {
                    ps_set_bit(&pta->pt[in->d], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->d], PTA_LOC_ESCAPED);
                }
            } else {
                /* Unknown/escaping/indirect call: every argument escapes. */
                if (in->call_args) {
                    for (int k = 0; k < in->call_nargs; k++)
                        PUSH_ESC(in->call_args[k]);
                }
                if (in->dst >= 0 && in->dst < nv && !in->is_float && in->width == 8) {
                    ps_set_bit(&pta->pt[in->dst], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->dst], PTA_LOC_ESCAPED);
                }
                if (in->b >= 0 && in->b < nv) {
                    ps_set_bit(&pta->pt[in->b], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->b], PTA_LOC_ESCAPED);
                }
                if (in->c >= 0 && in->c < nv) {
                    ps_set_bit(&pta->pt[in->c], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->c], PTA_LOC_ESCAPED);
                }
                if (in->d >= 0 && in->d < nv) {
                    ps_set_bit(&pta->pt[in->d], PTA_LOC_NONLOCAL);
                    ps_set_bit(&pta->pt[in->d], PTA_LOC_ESCAPED);
                }
            }
            /* Direct aggregate return written into caller slot *in->a. */
            if (in->a >= 0 && in->a < nv) {
                if (n_stnl >= cap_stnl) {
                    cap_stnl *= 2;
                    stnls = xrealloc(stnls, cap_stnl * sizeof(IRValue));
                }
                stnls[n_stnl++] = in->a;
            }
            continue;
        }
    }

    #undef PUSH_COPY
    #undef PUSH_ESC

    /* Build CSR adjacency list for COPY edges. */
    int *copy_head = pta_scratch(&g_ps_copy_head, (size_t)nv * sizeof(int));
    int *copy_next = n_copy ? pta_scratch(&g_ps_copy_next, n_copy * sizeof(int)) : NULL;
    IRValue *copy_dst = n_copy ? pta_scratch(&g_ps_copy_dst, n_copy * sizeof(IRValue)) : NULL;
    for (int i = 0; i < nv; i++) copy_head[i] = -1;
    for (size_t e = 0; e < n_copy; e++) {
        IRValue s = copies[e].src;
        copy_dst[e] = copies[e].dst;
        copy_next[e] = copy_head[s];
        copy_head[s] = (int)e;
    }

    /* FIFO worklist for SSA propagation. */
    int wl_cap = nv + 1;
    IRValue *wl = pta_scratch(&g_ps_wl, (size_t)wl_cap * sizeof(IRValue));
    char *in_wl = pta_scratch(&g_ps_in_wl, (size_t)nv);
    memset(in_wl, 0, (size_t)nv);
    int wl_h = 0, wl_t = 0;

    for (int v = 0; v < nv; v++) {
        if (!ps_is_empty(&pta->pt[v], nw)) {
            wl[wl_t++] = v;
            in_wl[v] = 1;
        }
    }

    /* Precompute global/restrict/nontrap masks. */
    ps_zero(&pta->global_mask, nw);
    ps_zero(&pta->restrict_mask, nw);
    ps_zero(&pta->nontrap_mask, nw);
    for (int l = PTA_LOC_FIRST_OBJ; l < pta->nlocs; l++) {
        if (pta->locs[l].kind == PTA_OBJ_GLOBAL) {
            ps_set_bit(&pta->global_mask, l);
            ps_set_bit(&pta->nontrap_mask, l);
        } else if (pta->locs[l].kind == PTA_OBJ_RESTRICT) {
            ps_set_bit(&pta->restrict_mask, l);
        } else if (pta->locs[l].kind == PTA_OBJ_ALLOCA) {
            ps_set_bit(&pta->nontrap_mask, l);
        }
    }

    PtaSet nl_esc_set;
    ps_zero(&nl_esc_set, nw);
    ps_set_bit(&nl_esc_set, PTA_LOC_NONLOCAL);
    ps_set_bit(&nl_esc_set, PTA_LOC_ESCAPED);

    PtaSet ext_trigger;
    ps_zero(&ext_trigger, nw);
    ps_set_bit(&ext_trigger, PTA_LOC_ANYTHING);
    ps_set_bit(&ext_trigger, PTA_LOC_NONLOCAL);
    ps_set_bit(&ext_trigger, PTA_LOC_ESCAPED);
    ps_union(&ext_trigger, &pta->global_mask, nw);
    ps_union(&ext_trigger, &pta->restrict_mask, nw);

    /* Fixed-point iteration. */
    int converged = 0;
    for (int round = 0; round < PTA_MAX_ROUNDS; round++) {
        int round_changed = 0;

        /* 1. Drain COPY worklist. */
        while (wl_h != wl_t) {
            IRValue u = wl[wl_h++];
            if (wl_h == wl_cap) wl_h = 0;
            in_wl[u] = 0;
            for (int e = copy_head[u]; e >= 0; e = copy_next[e]) {
                IRValue d = copy_dst[e];
                if (ps_union(&pta->pt[d], &pta->pt[u], nw)) {
                    round_changed = 1;
                    if (!in_wl[d]) {
                        wl[wl_t++] = d;
                        if (wl_t == wl_cap) wl_t = 0;
                        in_wl[d] = 1;
                    }
                }
            }
        }

        /* 2. Apply direct ESCAPE constraints. */
        for (size_t ei = 0; ei < n_esc; ei++) {
            if (ps_union(&pta->escaped, &pta->pt[escs[ei]], nw))
                round_changed = 1;
        }

        /* 3. Transitive closure of escaped: L in escaped => loc_pt[L] in escaped. */
        {
            int ec = 1;
            while (ec) {
                ec = 0;
                for (int l = PTA_LOC_FIRST_OBJ; l < pta->nlocs; l++) {
                    if (ps_has(&pta->escaped, l)) {
                        if (ps_union(&pta->escaped, &pta->loc_pt[l], nw)) {
                            ec = 1;
                            round_changed = 1;
                        }
                    }
                }
            }
        }

        /* Update ext_trigger with newly escaped locations. */
        ps_union(&ext_trigger, &pta->escaped, nw);

        /* 4. Apply STORE constraints. */
        for (size_t si = 0; si < n_store; si++) {
            IRValue pv = stores[si].ptr;
            IRValue vv = stores[si].val;
            if (ps_is_empty(&pta->pt[vv], nw)) continue;

            if (stores[si].is_alloca) {
                int loc = pta->alloca_loc[pv];
                if (loc >= PTA_LOC_FIRST_OBJ) {
                    if (ps_union(&pta->loc_pt[loc], &pta->pt[vv], nw))
                        round_changed = 1;
                    if (ps_has(&pta->escaped, loc)) {
                        if (ps_union(&pta->escaped, &pta->pt[vv], nw))
                            round_changed = 1;
                    }
                } else {
                    if (ps_union(&pta->escaped, &pta->pt[vv], nw))
                        round_changed = 1;
                }
            } else {
                const PtaSet *ps = &pta->pt[pv];
                if (stores[si].is_const_nonzero || ps_intersects(ps, &ext_trigger, nw)) {
                    if (ps_union(&pta->escaped, &pta->pt[vv], nw))
                        round_changed = 1;
                }
                for (int wi = 0; wi < nw; wi++) {
                    uint64_t bits = ps->w[wi];
                    if (wi == 0) bits &= ~((uint64_t)7);
                    while (bits) {
                        int bit = -1;
                        for (int b = 0; b < 64; b++) {
                            if (bits & ((uint64_t)1 << b)) { bit = wi * 64 + b; break; }
                        }
                        if (bit < 0) break;
                        bits &= ~((uint64_t)1 << (bit & 63));
                        if (bit < pta->nlocs) {
                            if (ps_union(&pta->loc_pt[bit], &pta->pt[vv], nw))
                                round_changed = 1;
                        }
                    }
                }
            }
        }

        /* 4b. Apply STORE_NONLOCAL (direct aggregate call returns into *a). */
        for (size_t si = 0; si < n_stnl; si++) {
            const PtaSet *ps = &pta->pt[stnls[si]];
            for (int wi = 0; wi < nw; wi++) {
                uint64_t bits = ps->w[wi];
                if (wi == 0) bits &= ~((uint64_t)7);
                while (bits) {
                    int bit = -1;
                        for (int b = 0; b < 64; b++) {
                            if (bits & ((uint64_t)1 << b)) { bit = wi * 64 + b; break; }
                        }
                        if (bit < 0) break;
                        bits &= ~((uint64_t)1 << (bit & 63));
                    if (bit < pta->nlocs) {
                        if (ps_union(&pta->loc_pt[bit], &nl_esc_set, nw))
                            round_changed = 1;
                    }
                }
            }
        }

        /* 4c. Apply MEMCPY constraints (*dst_ptr |= *src_ptr). */
        for (size_t mi = 0; mi < n_mc; mi++) {
            const PtaSet *dp = &pta->pt[mcs[mi].dst_ptr];
            const PtaSet *sp = &pta->pt[mcs[mi].src_ptr];
            PtaSet src_val;
            ps_zero(&src_val, nw);
            if (ps_has(sp, PTA_LOC_ANYTHING)) {
                ps_set_bit(&src_val, PTA_LOC_ANYTHING);
            } else {
                if (ps_intersects(sp, &ext_trigger, nw))
                    ps_union(&src_val, &nl_esc_set, nw);
                for (int wi = 0; wi < nw; wi++) {
                    uint64_t bits = sp->w[wi];
                    if (wi == 0) bits &= ~((uint64_t)7);
                    while (bits) {
                        int bit = -1;
                        for (int b = 0; b < 64; b++) {
                            if (bits & ((uint64_t)1 << b)) { bit = wi * 64 + b; break; }
                        }
                        if (bit < 0) break;
                        bits &= ~((uint64_t)1 << (bit & 63));
                        if (bit < pta->nlocs)
                            ps_union(&src_val, &pta->loc_pt[bit], nw);
                    }
                }
            }
            if (!ps_is_empty(&src_val, nw)) {
                if (ps_intersects(dp, &ext_trigger, nw)) {
                    if (ps_union(&pta->escaped, &src_val, nw))
                        round_changed = 1;
                }
                for (int wi = 0; wi < nw; wi++) {
                    uint64_t bits = dp->w[wi];
                    if (wi == 0) bits &= ~((uint64_t)7);
                    while (bits) {
                        int bit = -1;
                        for (int b = 0; b < 64; b++) {
                            if (bits & ((uint64_t)1 << b)) { bit = wi * 64 + b; break; }
                        }
                        if (bit < 0) break;
                        bits &= ~((uint64_t)1 << (bit & 63));
                        if (bit < pta->nlocs) {
                            if (ps_union(&pta->loc_pt[bit], &src_val, nw))
                                round_changed = 1;
                        }
                    }
                }
            }
        }

        /* 5. Apply LOAD constraints. */
        for (size_t li = 0; li < n_load; li++) {
            IRValue dv = loads[li].dst;
            IRValue pv = loads[li].ptr;
            int grew = 0;

            if (loads[li].is_alloca) {
                int loc = pta->alloca_loc[pv];
                if (loc >= PTA_LOC_FIRST_OBJ) {
                    if (ps_union(&pta->pt[dv], &pta->loc_pt[loc], nw))
                        grew = 1;
                    if (ps_has(&pta->escaped, loc)) {
                        if (ps_union(&pta->pt[dv], &nl_esc_set, nw))
                            grew = 1;
                    }
                } else {
                    if (ps_set_bit(&pta->pt[dv], PTA_LOC_ANYTHING))
                        grew = 1;
                }
            } else {
                const PtaSet *ps = &pta->pt[pv];
                if (ps_has(ps, PTA_LOC_ANYTHING)) {
                    if (ps_set_bit(&pta->pt[dv], PTA_LOC_ANYTHING))
                        grew = 1;
                } else {
                    if (ps_intersects(ps, &ext_trigger, nw)) {
                        if (ps_union(&pta->pt[dv], &nl_esc_set, nw))
                            grew = 1;
                    }
                    for (int wi = 0; wi < nw; wi++) {
                        uint64_t bits = ps->w[wi];
                        if (wi == 0) bits &= ~((uint64_t)7);
                        while (bits) {
                            int bit = -1;
                        for (int b = 0; b < 64; b++) {
                            if (bits & ((uint64_t)1 << b)) { bit = wi * 64 + b; break; }
                        }
                        if (bit < 0) break;
                        bits &= ~((uint64_t)1 << (bit & 63));
                            if (bit < pta->nlocs) {
                                if (ps_union(&pta->pt[dv], &pta->loc_pt[bit], nw))
                                    grew = 1;
                            }
                        }
                    }
                }
            }

            if (grew) {
                round_changed = 1;
                if (!in_wl[dv]) {
                    wl[wl_t++] = dv;
                    if (wl_t == wl_cap) wl_t = 0;
                    in_wl[dv] = 1;
                }
            }
        }

        if (!round_changed && wl_h == wl_t) {
            converged = 1;
            break;
        }
    }

    /* Finalize external_mask. */
    ps_zero(&pta->external_mask, nw);
    ps_set_bit(&pta->external_mask, PTA_LOC_ANYTHING);
    ps_set_bit(&pta->external_mask, PTA_LOC_NONLOCAL);
    ps_set_bit(&pta->external_mask, PTA_LOC_ESCAPED);
    ps_union(&pta->external_mask, &pta->global_mask, nw);
    ps_union(&pta->external_mask, &pta->restrict_mask, nw);
    ps_union(&pta->external_mask, &pta->escaped, nw);

    
    
    
    
    
    free(copies);
    free(stores);
    free(loads);
    free(stnls);
    free(mcs);
    free(escs);
    
    
    
    
    

    pta->valid = converged;
    if (!converged) {
        pta_free(pta);
    }
}

void pta_free(PtaResult *pta) {
    if (!pta) return;
    pta_pool_free(0, pta->locs);
    pta_pool_free(2, pta->pt);
    pta_pool_free(3, pta->loc_pt);
    pta_pool_free(1, pta->alloca_loc);
    memset(pta, 0, sizeof(*pta));
}

/* ------------------------------------------------------------------ */
/* Query helpers                                                       */
/* ------------------------------------------------------------------ */

static int pta_resolve_mem_set(const PtaResult *pta,
                               int obj_kind, IRValue base,
                               const char *gname, IRValue ptr,
                               PtaSet *out) {
    int nw = pta->nwords;
    ps_zero(out, nw);
    if (ptr >= 0 && ptr < pta->nv && !ps_is_empty(&pta->pt[ptr], nw)) {
        *out = pta->pt[ptr];
        return 1;
    }
    if (obj_kind == 2 && base >= 0 && base < pta->nv) {
        int loc = pta->alloca_loc[base];
        if (loc >= 0) {
            ps_set_bit(out, loc);
            return 1;
        }
    }
    if (obj_kind == 1 && gname) {
        int loc = pta_find_global_loc(pta, gname);
        if (loc >= 0) {
            ps_set_bit(out, loc);
            return 1;
        }
        ps_set_bit(out, PTA_LOC_NONLOCAL);
        return 1;
    }
    if ((obj_kind == 3 || obj_kind == 4 || obj_kind == 5)
        && base >= 0 && base < pta->nv && !ps_is_empty(&pta->pt[base], nw)) {
        *out = pta->pt[base];
        return 1;
    }
    return 0;
}

static int pta_sets_may_alias(const PtaResult *pta,
                              const PtaSet *a, const PtaSet *b) {
    int nw = pta->nwords;
    if (ps_is_empty(a, nw) || ps_is_empty(b, nw)) return 1;
    if (ps_has(a, PTA_LOC_ANYTHING) || ps_has(b, PTA_LOC_ANYTHING)) return 1;
    if (ps_intersects(a, b, nw)) return 1;

    uint64_t nl_esc = ((uint64_t)1 << PTA_LOC_NONLOCAL)
                    | ((uint64_t)1 << PTA_LOC_ESCAPED);
    if ((a->w[0] & nl_esc) && ps_intersects(b, &pta->external_mask, nw))
        return 1;
    if ((b->w[0] & nl_esc) && ps_intersects(a, &pta->external_mask, nw))
        return 1;

    /* Restrict parameter conservatively may alias globals. */
    if ((ps_intersects(a, &pta->restrict_mask, nw)
         && ps_intersects(b, &pta->global_mask, nw))
        || (ps_intersects(b, &pta->restrict_mask, nw)
            && ps_intersects(a, &pta->global_mask, nw)))
        return 1;

    return 0;
}

int pta_may_alias(const PtaResult *pta, IRValue p1, IRValue p2) {
    if (!pta || !pta->valid) return 1;
    if (p1 < 0 || p1 >= pta->nv || p2 < 0 || p2 >= pta->nv) return 1;
    return pta_sets_may_alias(pta, &pta->pt[p1], &pta->pt[p2]);
}

int pta_may_alias_mem(const PtaResult *pta,
                      int obj_kind1, IRValue base1, const char *gname1, IRValue ptr1,
                      int obj_kind2, IRValue base2, const char *gname2, IRValue ptr2) {
    if (!pta || !pta->valid) return 1;
    PtaSet s1, s2;
    if (!pta_resolve_mem_set(pta, obj_kind1, base1, gname1, ptr1, &s1)) return 1;
    if (!pta_resolve_mem_set(pta, obj_kind2, base2, gname2, ptr2, &s2)) return 1;
    return pta_sets_may_alias(pta, &s1, &s2);
}

int pta_escapes(const PtaResult *pta, IRValue ptr) {
    if (!pta || !pta->valid) return 1;
    if (ptr < 0 || ptr >= pta->nv) return 1;
    int nw = pta->nwords;
    if (ps_is_empty(&pta->pt[ptr], nw)) return 1;
    return ps_intersects(&pta->pt[ptr], &pta->external_mask, nw);
}

int pta_alloca_escapes(const PtaResult *pta, IRValue alloca_id) {
    if (!pta || !pta->valid) return 1;
    if (alloca_id < 0 || alloca_id >= pta->nv) return 1;
    int loc = pta->alloca_loc[alloca_id];
    if (loc < PTA_LOC_FIRST_OBJ) return 1;
    return ps_has(&pta->external_mask, loc);
}

int pta_points_only_nontrap(const PtaResult *pta, IRValue ptr) {
    if (!pta || !pta->valid) return 0;
    if (ptr < 0 || ptr >= pta->nv) return 0;
    int nw = pta->nwords;
    if (ps_is_empty(&pta->pt[ptr], nw)) return 0;
    for (int i = 0; i < nw; i++) {
        if (pta->pt[ptr].w[i] & ~pta->nontrap_mask.w[i])
            return 0;
    }
    return 1;
}

int pta_call_may_clobber(const PtaResult *pta, const IRModule *ir,
                         const IRInst *call,
                         int obj_kind, IRValue base, const char *gname, IRValue ptr) {
    (void)ir;
    if (!pta || !pta->valid || !call) return 1;
    if (call->op == IR_ASM || call->is_volatile) return 1;
    if (call->op != IR_CALL) return 1;
    if (pta_is_pure_bit_builtin(call)) return 0;

    PtaSet target;
    if (!pta_resolve_mem_set(pta, obj_kind, base, gname, ptr, &target))
        return 1;

    /* Aggregate return written directly into caller slot *call->a. */
    if (call->a >= 0 && call->a < pta->nv) {
        if (pta_sets_may_alias(pta, &pta->pt[call->a], &target))
            return 1;
    }

    if (pta_is_fresh_alloc_call(call)) return 0;
    if (pta_is_free_call(call)) {
        if (call->call_nargs >= 1 && call->call_args
            && call->call_args[0] >= 0 && call->call_args[0] < pta->nv)
            return pta_sets_may_alias(pta, &pta->pt[call->call_args[0]], &target);
        return 1;
    }
    if ((pta_is_memcpy_call(call) || pta_is_memset_call(call))
        && call->call_nargs >= 1 && call->call_args
        && call->call_args[0] >= 0 && call->call_args[0] < pta->nv) {
        return pta_sets_may_alias(pta, &pta->pt[call->call_args[0]], &target);
    }
    if (pta_readonly_libcall_kind(call) != 0) return 0;

    /* A direct callee with per-parameter nocapture may still write through
     * a non-escaping pointer argument (e.g. helper(&local_x) or **p where
     * local_x is reachable via p).  Expand transitive derefs when
     * writes_unknown is set before using external_mask to return 0. */
    if (call->call_callee < 0 && call->call_name && pta->callee_fn) {
        PtaCalleeInfo ci;
        memset(&ci, 0, sizeof(ci));
        if (pta->callee_fn(pta->callee_ctx, call->call_name, &ci)) {
            if (ci.is_const || ci.is_pure) return 0;
            if ((ci.no_escape || ci.has_escape_bits) && call->call_args) {
                for (int k = 0; k < call->call_nargs; k++) {
                    if (!ci.writes_unknown && k < 32
                        && !(ci.write_param_bits & (1u << k)))
                        continue;
                    IRValue av = call->call_args[k];
                    if (av >= 0 && av < pta->nv) {
                        PtaSet reach = pta->pt[av];
                        if (ci.writes_unknown) {
                            int nw = pta->nwords;
                            PtaSet work = reach;
                            for (int it = 0; it < 8; it++) {
                                PtaSet next;
                                ps_zero(&next, nw);
                                int any = 0;
                                for (int wi = 0; wi < nw; wi++) {
                                    uint64_t bits = work.w[wi];
                                    while (bits) {
                                        int b = 0;
                                        while (((bits >> b) & 1ULL) == 0) b++;
                                        bits &= ~(1ULL << b);
                                        int l = wi * 64 + b;
                                        if (l >= PTA_LOC_FIRST_OBJ && l < pta->nlocs) {
                                            if (ps_union(&next, &pta->loc_pt[l], nw))
                                                any = 1;
                                        }
                                    }
                                }
                                if (!any) break;
                                int added = 0;
                                for (int wi = 0; wi < nw; wi++) {
                                    uint64_t fresh = next.w[wi] & ~reach.w[wi];
                                    work.w[wi] = fresh;
                                    reach.w[wi] |= fresh;
                                    if (fresh) added = 1;
                                }
                                if (!added) break;
                            }
                        }
                        if (pta_sets_may_alias(pta, &reach, &target))
                            return 1;
                    }
                }
            }
        }
    }

    if (!ps_intersects(&target, &pta->external_mask, pta->nwords))
        return 0;

    return 1;
}

int pta_call_may_read(const PtaResult *pta, const IRModule *ir,
                      const IRInst *call,
                      int obj_kind, IRValue base, const char *gname, IRValue ptr) {
    (void)ir;
    if (!pta || !pta->valid || !call) return 1;
    if (call->op == IR_ASM || call->is_volatile) return 1;
    if (call->op != IR_CALL) return 1;
    if (pta_is_pure_bit_builtin(call)) return 0;
    if (pta_is_fresh_alloc_call(call)) {
        const char *n = pta_strip_builtin(call->call_name);
        if (strcmp(n, "strdup") != 0 && strcmp(n, "strndup") != 0)
            return 0;
        PtaSet target;
        if (!pta_resolve_mem_set(pta, obj_kind, base, gname, ptr, &target))
            return 1;
        if (call->call_nargs >= 1 && call->call_args
            && call->call_args[0] >= 0 && call->call_args[0] < pta->nv)
            return pta_sets_may_alias(pta, &pta->pt[call->call_args[0]], &target);
        return 1;
    }
    if (pta_is_free_call(call)) return 0;
    if (pta_is_memset_call(call)) return 0;

    PtaSet target;
    if (!pta_resolve_mem_set(pta, obj_kind, base, gname, ptr, &target))
        return 1;

    if (pta_is_memcpy_call(call) && call->call_nargs >= 2 && call->call_args
        && call->call_args[1] >= 0 && call->call_args[1] < pta->nv) {
        return pta_sets_may_alias(pta, &pta->pt[call->call_args[1]], &target);
    }

    int ro_kind = pta_readonly_libcall_kind(call);
    if (ro_kind != 0 && call->call_args) {
        if (call->call_nargs >= 1 && call->call_args[0] >= 0
            && call->call_args[0] < pta->nv
            && pta_sets_may_alias(pta, &pta->pt[call->call_args[0]], &target))
            return 1;
        if ((ro_kind == 2 || ro_kind == 4) && call->call_nargs >= 2
            && call->call_args[1] >= 0 && call->call_args[1] < pta->nv
            && pta_sets_may_alias(pta, &pta->pt[call->call_args[1]], &target))
            return 1;
        return 0;
    }

    if (call->call_callee < 0 && call->call_name && pta->callee_fn) {
        PtaCalleeInfo ci;
        memset(&ci, 0, sizeof(ci));
        if (pta->callee_fn(pta->callee_ctx, call->call_name, &ci)) {
            if (ci.is_const) return 0;
            if ((ci.no_escape || ci.has_escape_bits) && call->call_args) {
                for (int k = 0; k < call->call_nargs; k++) {
                    if (!ci.reads_unknown && k < 32
                        && !(ci.read_param_bits & (1u << k)))
                        continue;
                    IRValue av = call->call_args[k];
                    if (av >= 0 && av < pta->nv
                        && pta_sets_may_alias(pta, &pta->pt[av], &target))
                        return 1;
                }
                if (!ps_intersects(&target, &pta->external_mask, pta->nwords))
                    return 0;
            }
        }
    }

    if (!ps_intersects(&target, &pta->external_mask, pta->nwords))
        return 0;

    return 1;
}
