#include "fakecc/domtree.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */


/* Dominator-tree Euler intervals: a dominates b iff tin[a] <= tin[b]
 * and tout[b] <= tout[a].  Built once per tree so queries are O(1)
 * instead of walking the idom chain.  Unreachable blocks are roots of
 * their own trees (idom == -1) and therefore dominate only themselves. */
static void domtree_build_intervals(DomTree *dt) {
    size_t n = dt->n;
    free(dt->tin);
    free(dt->tout);
    dt->tin = NULL;
    dt->tout = NULL;
    if (n == 0 || !dt->idom) return;
    dt->tin = xmalloc(n * sizeof(int));
    dt->tout = xmalloc(n * sizeof(int));
    int *head = xmalloc(n * sizeof(int));
    int *next = xmalloc(n * sizeof(int));
    int *stack = xmalloc(n * sizeof(int));
    int *iter = xmalloc(n * sizeof(int));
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
    free(head);
    free(next);
    free(stack);
    free(iter);
}

void domtree_build_idom(DomTree *dt, const CFG *cfg) {
    size_t n = cfg->num;
    dt->n = n;
    dt->tin = NULL;
    dt->tout = NULL;
    dt->idom = xmalloc((n ? n : 1) * sizeof(int));
    dt->df = NULL;
    dt->df_len = NULL;
    for (size_t i = 0; i < n; i++) dt->idom[i] = -1;
    if (n == 0) return;

    /* Entry dominates itself — mark with a sentinel distinct from -1,
     * so it is recognised as "processed" during the dataflow iteration. */
    dt->idom[cfg->entry] = (int)cfg->entry;

    /* --- RPO numbering for the intersect step ---
     * The Cooper-Harvey-Kennedy intersect walks up idom chains
     * comparing RPO numbers: while (rpo[f1] > rpo[f2]) f1 = idom[f1].
     * This is correct as long as rpo[entry] == 0 and idom nodes always
     * have strictly smaller RPO numbers than their children. */
    int *rpo = cfg_rpo(cfg);
    if (!rpo) {
        rpo = xmalloc(n * sizeof(int));
        for (size_t i = 0; i < n; i++) rpo[i] = (int)i;
    }

    /* Order blocks by RPO so iterative dataflow converges in ~2 passes. */
    int *order = xmalloc(n * sizeof(int));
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

    free(order);
    free(rpo);

    /* Entry's idom is conventionally -1 (no parent). */
    dt->idom[cfg->entry] = -1;
    domtree_build_intervals(dt);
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
    free(dt->tin);
    free(dt->tout);
    dt->tin = NULL;
    dt->tout = NULL;
    if (dt->df) {
        for (size_t i = 0; i < dt->n; i++) free(dt->df[i]);
        free(dt->df);
    }
    free(dt->df_len);
    free(dt->idom);
    dt->idom = NULL;
    dt->df = NULL;
    dt->df_len = NULL;
    dt->n = 0;
}
