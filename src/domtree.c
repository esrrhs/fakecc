#include "fakecc/domtree.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Reusable pool for packed (idom, tin, tout) arrays                  */
/* ------------------------------------------------------------------ */

#define DT_POOL_SLOTS 4

typedef struct {
    int   *buf;
    size_t cap;
    int    in_use;
} DtBufSlot;

static DtBufSlot g_dt_pool[DT_POOL_SLOTS];

static int *dt_pool_alloc(size_t need) {
    for (int i = 0; i < DT_POOL_SLOTS; i++) {
        if (!g_dt_pool[i].in_use) {
            g_dt_pool[i].in_use = 1;
            if (g_dt_pool[i].cap < need) {
                size_t nc = g_dt_pool[i].cap ? g_dt_pool[i].cap * 2 : 192;
                while (nc < need) nc *= 2;
                g_dt_pool[i].buf = xrealloc(g_dt_pool[i].buf, nc * sizeof(int));
                g_dt_pool[i].cap = nc;
            }
            return g_dt_pool[i].buf;
        }
    }
    return xmalloc(need * sizeof(int));
}

static void dt_pool_free(int *ptr) {
    if (!ptr) return;
    for (int i = 0; i < DT_POOL_SLOTS; i++) {
        if (g_dt_pool[i].in_use && g_dt_pool[i].buf == ptr) {
            g_dt_pool[i].in_use = 0;
            return;
        }
    }
    free(ptr);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */


/* Dominator-tree Euler intervals: a dominates b iff tin[a] <= tin[b]
 * and tout[b] <= tout[a].  Built once per tree so queries are O(1)
 * instead of walking the idom chain.  Unreachable blocks are roots of
 * their own trees (idom == -1) and therefore dominate only themselves. */
static void domtree_build_intervals(DomTree *dt, int *scratch) {
    size_t n = dt->n;
    if (n == 0 || !dt->idom || !dt->tin || !dt->tout) return;
    int *head = scratch;
    int *next = scratch + n;
    int *stack = scratch + 2 * n;
    int *iter = scratch + 3 * n;
    for (size_t i = 0; i < n; i++) {
        head[i] = -1;
        next[i] = -1;
        dt->tin[i] = 0;
        dt->tout[i] = 0;
    }
    /* Children lists.  Skip self-loops and parents outside the tree. */
    for (size_t i = 0; i < n; i++) {
        int p = dt->idom[i];
        if (p < 0 || (size_t)p >= n || p == (int)i) continue;
        next[i] = head[p];
        head[p] = (int)i;
    }
    int timer = 0;
    for (size_t r = 0; r < n; r++) {
        int p = dt->idom[r];
        int is_root = (p < 0 || (size_t)p >= n || p == (int)r);
        if (!is_root) continue;
        int sp = 0;
        stack[sp] = (int)r;
        iter[sp] = head[r];
        dt->tin[r] = ++timer;
        sp++;
        while (sp > 0) {
            int u = stack[sp - 1];
            int c = iter[sp - 1];
            if (c < 0) {
                dt->tout[u] = ++timer;
                sp--;
                continue;
            }
            iter[sp - 1] = next[c];
            stack[sp] = c;
            iter[sp] = head[c];
            dt->tin[c] = ++timer;
            sp++;
        }
    }
}

static void domtree_build_idom_uncached(DomTree *dt, const CFG *cfg) {
    size_t n = cfg->num;
    dt->n = n;
    dt->df = NULL;
    dt->df_len = NULL;
    if (n == 0) {
        dt->idom = xmalloc(sizeof(int));
        dt->tin = NULL;
        dt->tout = NULL;
        return;
    }

    /* Pack idom, tin, tout into a single pooled allocation (freed via dt->idom). */
    int *packed = dt_pool_alloc(3 * n);
    dt->idom = packed;
    dt->tin = packed + n;
    dt->tout = packed + 2 * n;

    static unsigned long g_dt_cache_gen;
    static size_t g_dt_cache_n;
    static int *g_dt_cache_buf;
    static size_t g_dt_cache_cap;
    if (cfg->cache_gen != 0 && cfg->cache_gen == g_dt_cache_gen
        && n == g_dt_cache_n && g_dt_cache_buf) {
        memcpy(packed, g_dt_cache_buf, 3 * n * sizeof(int));
        return;
    }

    for (size_t i = 0; i < n; i++) dt->idom[i] = -1;

    /* Entry dominates itself — mark with a sentinel distinct from -1,
     * so it is recognised as "processed" during the dataflow iteration. */
    dt->idom[cfg->entry] = (int)cfg->entry;

    static int *g_dt_scratch;
    static size_t g_dt_scratch_cap;
    size_t need = 4 * n;
    if (need > g_dt_scratch_cap) {
        size_t cap = g_dt_scratch_cap ? g_dt_scratch_cap * 2 : 512;
        while (cap < need) cap *= 2;
        g_dt_scratch = xrealloc(g_dt_scratch, cap * sizeof(int));
        g_dt_scratch_cap = cap;
    }
    int *scratch = g_dt_scratch;
    int *rpo = scratch;
    int *order = scratch + n;

    cfg_rpo_into(cfg, rpo);

    /* Order blocks by RPO so iterative dataflow converges in ~2 passes. */
    size_t num_reach = 0;
    for (size_t i = 0; i < n; i++) {
        if (rpo[i] >= 0 && (size_t)rpo[i] < n) {
            order[rpo[i]] = (int)i;
            num_reach++;
        }
    }

    /* --- Iterative dataflow --- */
    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t idx = 0; idx < num_reach; idx++) {
            int b = order[idx];
            if (b == cfg->entry) continue;
            CFGBlock *blk = &cfg->blocks[b];

            int new_idom = -1;
            for (size_t i = 0; i < blk->num_preds; i++) {
                int p = blk->preds[i];
                if (dt->idom[p] != -1) {
                    new_idom = p;
                    break;
                }
            }
            if (new_idom == -1) continue;

            for (size_t i = 0; i < blk->num_preds; i++) {
                int p = blk->preds[i];
                if (p == new_idom) continue;
                if (dt->idom[p] == -1) continue;

                int f1 = new_idom, f2 = p;
                while (f1 != f2) {
                    while (rpo[f1] > rpo[f2]) f1 = dt->idom[f1];
                    while (rpo[f2] > rpo[f1]) f2 = dt->idom[f2];
                }
                new_idom = f1;
            }

            if (dt->idom[b] != new_idom) {
                dt->idom[b] = new_idom;
                changed = 1;
            }
        }
    }

    /* Entry's idom is conventionally -1 (no parent). */
    dt->idom[cfg->entry] = -1;
    domtree_build_intervals(dt, scratch);
    if (cfg->cache_gen != 0) {
        size_t need_c = 3 * n;
        if (need_c > g_dt_cache_cap) {
            size_t nc = g_dt_cache_cap ? g_dt_cache_cap * 2 : 192;
            while (nc < need_c) nc *= 2;
            g_dt_cache_buf = xrealloc(g_dt_cache_buf, nc * sizeof(int));
            g_dt_cache_cap = nc;
        }
        memcpy(g_dt_cache_buf, packed, need_c * sizeof(int));
        g_dt_cache_n = n;
        g_dt_cache_gen = cfg->cache_gen;
    }
}

void domtree_build(DomTree *dt, const CFG *cfg) {
    domtree_build_idom(dt, cfg);
    size_t n = cfg->num;
    if (n == 0) return;

    /* --- Dominance frontiers ---
     * For each block b with ≥ 2 predecessors: for each predecessor p,
     * walk up the idom chain from p toward idom[b], adding b to
     * DF[runner] for each intermediate node. */
    dt->df = xmalloc(n * sizeof(int *));
    dt->df_len = xmalloc(n * sizeof(size_t));
    size_t *df_cap = xmalloc(n * sizeof(size_t));
    for (size_t i = 0; i < n; i++) {
        dt->df[i] = NULL;
        dt->df_len[i] = 0;
        df_cap[i] = 0;
    }

    for (size_t bi = 0; bi < n; bi++) {
        CFGBlock *b = &cfg->blocks[bi];
        if (b->num_preds < 2) continue;
        for (size_t i = 0; i < b->num_preds; i++) {
            int runner = b->preds[i];
            while (runner != -1 && runner != dt->idom[bi]) {
                int found = 0;
                for (size_t k = 0; k < dt->df_len[runner]; k++)
                    if (dt->df[runner][k] == (int)bi) { found = 1; break; }
                if (!found) {
                    if (dt->df_len[runner] >= df_cap[runner]) {
                        df_cap[runner] = df_cap[runner] ? df_cap[runner] * 2 : 4;
                        dt->df[runner] = xrealloc(dt->df[runner], df_cap[runner] * sizeof(int));
                    }
                    dt->df[runner][dt->df_len[runner]++] = (int)bi;
                }
                runner = dt->idom[runner];
            }
        }
    }
    free(df_cap);
}

int domtree_dominates(const DomTree *dt, int a, int b) {
    if (dt->tin && dt->tout && a >= 0 && b >= 0
        && (size_t)a < dt->n && (size_t)b < dt->n) {
        return dt->tin[a] <= dt->tin[b] && dt->tout[b] <= dt->tout[a];
    }
    int runner = b;
    while (runner != -1) {
        if (runner == a) return 1;
        if (runner == dt->idom[runner]) break; /* safety: self-loop */
        runner = dt->idom[runner];
    }
    return 0;
}

void domtree_free(DomTree *dt) {
    /* tin and tout point into dt->idom's packed allocation. */
    dt->tin = NULL;
    dt->tout = NULL;
    if (dt->df) {
        for (size_t i = 0; i < dt->n; i++) free(dt->df[i]);
        free(dt->df);
    }
    free(dt->df_len);
    dt_pool_free(dt->idom);
    dt->idom = NULL;
    dt->df = NULL;
    dt->df_len = NULL;
    dt->n = 0;
}


extern unsigned long cfg_analysis_generation(void);

static int *g_dt_cache_packed;
static size_t g_dt_cache_n;
static unsigned long g_dt_cache_gen;
static int g_dt_cache_valid;

void domtree_build_idom(DomTree *dt, const CFG *cfg) {
    unsigned long gen = cfg_analysis_generation();
    if (g_dt_cache_valid && g_dt_cache_gen == gen && g_dt_cache_n == cfg->num && cfg->num > 0) {
        size_t n = cfg->num;
        dt->n = n;
        dt->df = NULL;
        dt->df_len = NULL;
        int *packed = dt_pool_alloc(3 * n);
        memcpy(packed, g_dt_cache_packed, 3 * n * sizeof(int));
        dt->idom = packed;
        dt->tin = packed + n;
        dt->tout = packed + 2 * n;
        return;
    }
    domtree_build_idom_uncached(dt, cfg);
    if (cfg->num > 0 && dt->idom) {
        size_t n = cfg->num;
        free(g_dt_cache_packed);
        g_dt_cache_packed = malloc(3 * n * sizeof(int));
        if (g_dt_cache_packed) {
            memcpy(g_dt_cache_packed, dt->idom, 3 * n * sizeof(int));
            g_dt_cache_n = n;
            g_dt_cache_gen = gen;
            g_dt_cache_valid = 1;
        } else {
            g_dt_cache_valid = 0;
        }
    }
}
