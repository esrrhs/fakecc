#include "fakecc/cfg.h"
#include "fakecc/common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

#define CFG_POOL_SLOTS 4

typedef struct {
    CFGBlock *blocks;
    size_t    cap;
    int       in_use;
} CfgBlocksSlot;

typedef struct {
    int   *map;
    size_t cap;
    int    in_use;
} CfgLmapSlot;

static CfgBlocksSlot g_cfg_blocks_pool[CFG_POOL_SLOTS];
static CfgLmapSlot   g_cfg_lmap_pool[CFG_POOL_SLOTS];

static CFGBlock *cfg_pool_alloc_blocks(size_t need, size_t *out_cap) {
    for (int i = 0; i < CFG_POOL_SLOTS; i++) {
        if (!g_cfg_blocks_pool[i].in_use) {
            g_cfg_blocks_pool[i].in_use = 1;
            if (g_cfg_blocks_pool[i].cap < need) {
                size_t nc = g_cfg_blocks_pool[i].cap ? g_cfg_blocks_pool[i].cap * 2 : 64;
                while (nc < need) nc *= 2;
                g_cfg_blocks_pool[i].blocks = xrealloc(g_cfg_blocks_pool[i].blocks, nc * sizeof(CFGBlock));
                g_cfg_blocks_pool[i].cap = nc;
            }
            *out_cap = g_cfg_blocks_pool[i].cap;
            return g_cfg_blocks_pool[i].blocks;
        }
    }
    *out_cap = need;
    return xmalloc(need * sizeof(CFGBlock));
}

static void cfg_pool_free_blocks(CFGBlock *ptr) {
    if (!ptr) return;
    for (int i = 0; i < CFG_POOL_SLOTS; i++) {
        if (g_cfg_blocks_pool[i].in_use && g_cfg_blocks_pool[i].blocks == ptr) {
            g_cfg_blocks_pool[i].in_use = 0;
            return;
        }
    }
    free(ptr);
}

static int *cfg_pool_alloc_lmap(size_t need) {
    for (int i = 0; i < CFG_POOL_SLOTS; i++) {
        if (!g_cfg_lmap_pool[i].in_use) {
            g_cfg_lmap_pool[i].in_use = 1;
            if (g_cfg_lmap_pool[i].cap < need) {
                size_t nc = g_cfg_lmap_pool[i].cap ? g_cfg_lmap_pool[i].cap * 2 : 64;
                while (nc < need) nc *= 2;
                g_cfg_lmap_pool[i].map = xrealloc(g_cfg_lmap_pool[i].map, nc * sizeof(int));
                g_cfg_lmap_pool[i].cap = nc;
            }
            return g_cfg_lmap_pool[i].map;
        }
    }
    return xmalloc(need * sizeof(int));
}

static void cfg_pool_free_lmap(int *ptr) {
    if (!ptr) return;
    for (int i = 0; i < CFG_POOL_SLOTS; i++) {
        if (g_cfg_lmap_pool[i].in_use && g_cfg_lmap_pool[i].map == ptr) {
            g_cfg_lmap_pool[i].in_use = 0;
            return;
        }
    }
    free(ptr);
}

static void cfg_init(CFG *g) {
    g->blocks = NULL;
    g->num = 0;
    g->cap = 0;
    g->entry = 0;
    g->label_map = NULL;
    g->label_map_cap = 0;
    g->cache_gen = 0;
}

static CFGBlock *cfg_new_block(CFG *g, size_t start) {
    if (g->num >= g->cap) {
        size_t old_cap = g->cap;
        g->cap = g->cap ? g->cap * 2 : 16;
        CFGBlock *old_blocks = g->blocks;
        g->blocks = xrealloc(g->blocks, g->cap * sizeof(CFGBlock));
        for (int pi = 0; pi < CFG_POOL_SLOTS; pi++) {
            if (g_cfg_blocks_pool[pi].in_use && g_cfg_blocks_pool[pi].blocks == old_blocks) {
                g_cfg_blocks_pool[pi].blocks = g->blocks;
                g_cfg_blocks_pool[pi].cap = g->cap;
                break;
            }
        }
        if (g->blocks != old_blocks && old_cap > 0) {
            for (size_t i = 0; i < g->num; i++) {
                if (g->blocks[i].cap_preds == 2 && g->blocks[i].preds != NULL)
                    g->blocks[i].preds = g->blocks[i].preds_buf;
                if (g->blocks[i].cap_succs == 2 && g->blocks[i].succs != NULL)
                    g->blocks[i].succs = g->blocks[i].succs_buf;
            }
        }
    }
    CFGBlock *b = &g->blocks[g->num];
    b->id = (int)g->num;
    b->label = -1;
    b->start = start;
    b->end = start;
    b->preds = b->preds_buf;
    b->num_preds = 0;
    b->cap_preds = 2;
    b->succs = b->succs_buf;
    b->num_succs = 0;
    b->cap_succs = 2;
    g->num++;
    return b;
}

static void block_add_pred(CFGBlock *b, int pred) {
    for (size_t i = 0; i < b->num_preds; i++)
        if (b->preds[i] == pred) return;
    if (b->num_preds >= b->cap_preds) {
        size_t ncap = b->cap_preds * 2;
        if (b->preds == b->preds_buf) {
            int *p = xmalloc(ncap * sizeof(int));
            memcpy(p, b->preds_buf, b->num_preds * sizeof(int));
            b->preds = p;
        } else {
            b->preds = xrealloc(b->preds, ncap * sizeof(int));
        }
        b->cap_preds = ncap;
    }
    b->preds[b->num_preds++] = pred;
}

static void block_add_succ(CFGBlock *b, int succ) {
    for (size_t i = 0; i < b->num_succs; i++)
        if (b->succs[i] == succ) return;
    if (b->num_succs >= b->cap_succs) {
        size_t ncap = b->cap_succs * 2;
        if (b->succs == b->succs_buf) {
            int *p = xmalloc(ncap * sizeof(int));
            memcpy(p, b->succs_buf, b->num_succs * sizeof(int));
            b->succs = p;
        } else {
            b->succs = xrealloc(b->succs, ncap * sizeof(int));
        }
        b->cap_succs = ncap;
    }
    b->succs[b->num_succs++] = succ;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void cfg_link(CFG *g, int from, int to) {
    block_add_succ(&g->blocks[from], to);
    block_add_pred(&g->blocks[to], from);
}

void cfg_free(CFG *g) {
    for (size_t i = 0; i < g->num; i++) {
        if (g->blocks[i].preds != g->blocks[i].preds_buf)
            free(g->blocks[i].preds);
        if (g->blocks[i].succs != g->blocks[i].succs_buf)
            free(g->blocks[i].succs);
    }
    cfg_pool_free_blocks(g->blocks);
    cfg_pool_free_lmap(g->label_map);
    g->blocks = NULL;
    g->num = 0;
    g->cap = 0;
    g->label_map = NULL;
    g->label_map_cap = 0;
}

int cfg_find_label(const CFG *g, int label) {
    if (g->label_map) {
        if (label >= 0 && label < g->label_map_cap)
            return g->label_map[label];
        return -1;
    }
    for (size_t i = 0; i < g->num; i++)
        if (g->blocks[i].label == label)
            return (int)i;
    return -1;
}

static void cfg_build_uncached(CFG *g, const IRInstArray *insts) {
    cfg_init(g);
    if (insts->len == 0) {
        cfg_new_block(g, 0);
        return;
    }

    /* Pre-count upper bound on blocks so g->blocks is allocated once. */
    size_t est = 2;
    for (size_t i = 0; i < insts->len; i++) {
        IROpcode op = insts->data[i].op;
        if (op == IR_LABEL || op == IR_BR || op == IR_CBR
            || op == IR_BR_TABLE || op == IR_JMP_PTR || op == IR_RETURN)
            est++;
    }
    g->blocks = cfg_pool_alloc_blocks(est, &g->cap);

    /* Pass 1: identify leaders and create blocks. */
    CFGBlock *cur = cfg_new_block(g, 0);
    for (size_t i = 0; i < insts->len; i++) {
        IRInst *inst = &insts->data[i];
        if (inst->op == IR_LABEL) {
            /* A label is a leader: close the previous block (if non-empty)
             * and start a new one. */
            if (cur->end > cur->start) {
                cur = cfg_new_block(g, i);
            }
            cur->label = inst->imm;
            cur->end = i + 1;
            continue;
        }
        cur->end = i + 1;
        if (inst->op == IR_BR || inst->op == IR_CBR || inst->op == IR_BR_TABLE
            || inst->op == IR_JMP_PTR || inst->op == IR_RETURN) {
            /* Terminator ends the block */
            if (i + 1 < insts->len) {
                cur = cfg_new_block(g, i + 1);
            }
        }
    }

    /* Build O(1) label -> block index map. */
    int max_lbl = -1;
    for (size_t bi = 0; bi < g->num; bi++) {
        if (g->blocks[bi].label > max_lbl) max_lbl = g->blocks[bi].label;
    }
    if (max_lbl >= 0 && max_lbl < 1000000) {
        g->label_map_cap = max_lbl + 1;
        g->label_map = cfg_pool_alloc_lmap((size_t)g->label_map_cap);
        memset(g->label_map, -1, (size_t)g->label_map_cap * sizeof(int));
        for (size_t bi = 0; bi < g->num; bi++) {
            int l = g->blocks[bi].label;
            if (l >= 0 && l < g->label_map_cap && g->label_map[l] < 0)
                g->label_map[l] = (int)bi;
        }
    }

    /* Pass 2: link successors. Fall-through applies when a block does not
     * end in an unconditional terminator. */
    for (size_t bi = 0; bi < g->num; bi++) {
        CFGBlock *b = &g->blocks[bi];
        if (b->start >= b->end) {
            /* Empty block: falls through to next */
            if (bi + 1 < g->num)
                cfg_link(g, (int)bi, (int)bi + 1);
            continue;
        }
        IRInst *last = &insts->data[b->end - 1];
        switch (last->op) {
        case IR_BR: {
            int t = cfg_find_label(g, last->imm);
            if (t >= 0) cfg_link(g, (int)bi, t);
            break;
        }
        case IR_CBR: {
            int t = cfg_find_label(g, last->imm);
            int f = cfg_find_label(g, last->b);
            if (t >= 0) cfg_link(g, (int)bi, t);
            if (f >= 0) cfg_link(g, (int)bi, f);
            break;
        }
        case IR_BR_TABLE: {
            int d = cfg_find_label(g, last->imm);
            if (d >= 0) cfg_link(g, (int)bi, d);
            for (int k = 0; k < last->call_nargs; k++) {
                int t = cfg_find_label(g, last->call_args[k]);
                if (t >= 0) cfg_link(g, (int)bi, t);
            }
            break;
        }
        case IR_JMP_PTR: {
            /* Computed goto may branch to any label whose address is taken
             * via IR_LADDR in this function.  Linking all such targets makes
             * CFG reachability, dominators, liveness, and mem2reg sound. */
            for (size_t k = 0; k < insts->len; k++) {
                if (insts->data[k].op != IR_LADDR) continue;
                int t = cfg_find_label(g, insts->data[k].imm);
                if (t >= 0) cfg_link(g, (int)bi, t);
            }
            break;
        }
        case IR_RETURN:
            /* No successor */
            break;
        default:
            /* Fall through to next block */
            if (bi + 1 < g->num)
                cfg_link(g, (int)bi, (int)bi + 1);
            break;
        }
    }
}

static char *g_rpo_scratch;
static size_t g_rpo_scratch_cap;

void cfg_rpo_into(const CFG *g, int *rpo) {
    size_t n = g->num;
    if (n == 0) return;

    size_t sz_sn = n * sizeof(size_t);
    size_t sz_int = n * sizeof(int);
    size_t need = sz_sn + 2 * sz_int + n;
    if (need > g_rpo_scratch_cap) {
        size_t cap = g_rpo_scratch_cap ? g_rpo_scratch_cap * 2 : 4096;
        while (cap < need) cap *= 2;
        g_rpo_scratch = xrealloc(g_rpo_scratch, cap);
        g_rpo_scratch_cap = cap;
    }
    size_t *stack_next = (size_t *)g_rpo_scratch;
    int *postorder = (int *)(g_rpo_scratch + sz_sn);
    int *stack_blocks = postorder + n;
    char *visited = (char *)(stack_blocks + n);
    memset(visited, 0, n);
    size_t po_len = 0;

    /* Push entry block */
    stack_blocks[0] = g->entry;
    stack_next[0] = 0;
    size_t stack_len = 1;
    visited[g->entry] = 1;

    while (stack_len > 0) {
        int b = stack_blocks[stack_len - 1];
        size_t ci = stack_next[stack_len - 1];
        CFGBlock *blk = &g->blocks[b];

        int found = 0;
        while (ci < blk->num_succs) {
            int s = blk->succs[ci];
            if (!visited[s]) {
                visited[s] = 1;
                stack_next[stack_len - 1] = ci + 1;
                stack_blocks[stack_len] = s;
                stack_next[stack_len] = 0;
                stack_len++;
                found = 1;
                break;
            }
            ci++;
        }
        if (!found) {
            postorder[po_len++] = b;
            stack_len--;
        }
    }

    for (size_t i = 0; i < n; i++) rpo[i] = 0x7fffffff;
    for (size_t i = 0; i < po_len; i++)
        rpo[postorder[po_len - 1 - i]] = (int)i;

}

int *cfg_rpo(const CFG *g) {
    size_t n = g->num;
    if (n == 0) return NULL;
    int *rpo = xmalloc(n * sizeof(int));
    cfg_rpo_into(g, rpo);
    return rpo;
}


/* ------------------------------------------------------------------ */
/* CFG result cache: identical control-flow rebuilds clone the last
 * graph instead of rescanning leaders and relinking edges.  The cached
 * graph is never handed to callers, so later mutations of a returned
 * CFG cannot corrupt the cache.  The signature records every opcode
 * plus the branch/label operands that decide block boundaries and edges.
 * ------------------------------------------------------------------ */

typedef struct {
    int op;
    int b;
    int64_t imm;
    int nargs;
    IRValue *args;
} CfgSigEnt;

static CfgSigEnt *g_cfg_sig;
static size_t g_cfg_sig_len;
static size_t g_cfg_sig_cap;
static CFG g_cfg_cache;
static size_t g_cfg_cache_blocks_cap;
static int g_cfg_cache_lmap_alloc;
static int g_cfg_cache_valid;

#define cfg_is_cf_op(op)     ((op) == IR_LABEL || (op) == IR_BR || (op) == IR_CBR      || (op) == IR_BR_TABLE || (op) == IR_JMP_PTR || (op) == IR_RETURN      || (op) == IR_LADDR)

static void cfg_sig_capture(const IRInstArray *insts) {
    size_t n = insts->len;
    if (n > g_cfg_sig_cap) {
        size_t nc = g_cfg_sig_cap ? g_cfg_sig_cap * 2 : 64;
        size_t old_cap = g_cfg_sig_cap;
        while (nc < n) nc *= 2;
        g_cfg_sig = xrealloc(g_cfg_sig, nc * sizeof(CfgSigEnt));
        memset(g_cfg_sig + old_cap, 0, (nc - old_cap) * sizeof(CfgSigEnt));
        g_cfg_sig_cap = nc;
    }
    for (size_t i = 0; i < n; i++) {
        const IRInst *in = &insts->data[i];
        if (g_cfg_sig[i].args) {
            free(g_cfg_sig[i].args);
            g_cfg_sig[i].args = NULL;
            g_cfg_sig[i].nargs = 0;
        }
        IROpcode iop = in->op;
        if (cfg_is_cf_op(iop)) {
            g_cfg_sig[i].op = (int)iop;
            g_cfg_sig[i].b = in->b;
            g_cfg_sig[i].imm = in->imm;
            if (in->op == IR_BR_TABLE && in->call_nargs > 0 && in->call_args) {
                g_cfg_sig[i].nargs = in->call_nargs;
                g_cfg_sig[i].args = xmalloc((size_t)in->call_nargs * sizeof(IRValue));
                memcpy(g_cfg_sig[i].args, in->call_args, (size_t)in->call_nargs * sizeof(IRValue));
            }
        } else {
            g_cfg_sig[i].op = -1;
        }
    }
    g_cfg_sig_len = n;
}

static int cfg_sig_equal(const IRInstArray *insts) {
    if (!g_cfg_cache_valid || insts->len != g_cfg_sig_len) return 0;
    for (size_t i = 0; i < insts->len; i++) {
        const IRInst *in = &insts->data[i];
        const CfgSigEnt *e = &g_cfg_sig[i];
        IROpcode iop = in->op;
        int op = cfg_is_cf_op(iop) ? (int)iop : -1;
        if (e->op != op) return 0;
        if (op >= 0) {
            if (e->b != in->b || e->imm != in->imm) return 0;
            if (in->op == IR_BR_TABLE) {
                int nargs = (in->call_args && in->call_nargs > 0) ? in->call_nargs : 0;
                if (e->nargs != nargs) return 0;
                for (int k = 0; k < nargs; k++)
                    if (e->args[k] != in->call_args[k]) return 0;
            }
        }
    }
    return 1;
}

static void cfg_clone_from_cache(CFG *g) {
    cfg_init(g);
    size_t n = g_cfg_cache.num;
    size_t cap = 0;
    g->blocks = cfg_pool_alloc_blocks(n ? n : 1, &cap);
    g->cap = cap;
    g->num = n;
    g->entry = g_cfg_cache.entry;
    for (size_t i = 0; i < n; i++) {
        const CFGBlock *src = &g_cfg_cache.blocks[i];
        CFGBlock *dst = &g->blocks[i];
        *dst = *src;
        dst->preds = dst->preds_buf;
        dst->succs = dst->succs_buf;
        if (src->num_preds <= 2) {
            for (size_t k = 0; k < src->num_preds; k++)
                dst->preds_buf[k] = src->preds[k];
            dst->cap_preds = 2;
        } else {
            dst->preds = xmalloc(src->cap_preds * sizeof(int));
            memcpy(dst->preds, src->preds, src->num_preds * sizeof(int));
            dst->cap_preds = src->cap_preds;
        }
        if (src->num_succs <= 2) {
            for (size_t k = 0; k < src->num_succs; k++)
                dst->succs_buf[k] = src->succs[k];
            dst->cap_succs = 2;
        } else {
            dst->succs = xmalloc(src->cap_succs * sizeof(int));
            memcpy(dst->succs, src->succs, src->num_succs * sizeof(int));
            dst->cap_succs = src->cap_succs;
        }
    }
    if (g_cfg_cache.label_map && g_cfg_cache.label_map_cap > 0) {
        g->label_map_cap = g_cfg_cache.label_map_cap;
        g->label_map = cfg_pool_alloc_lmap((size_t)g->label_map_cap);
        memcpy(g->label_map, g_cfg_cache.label_map, (size_t)g->label_map_cap * sizeof(int));
    }
}

static void cfg_cache_store(const CFG *g) {
    /* Reuse previous cache block/lmap buffers across misses to avoid churn. */
    if (g_cfg_cache.blocks) {
        for (size_t i = 0; i < g_cfg_cache.num; i++) {
            if (g_cfg_cache.blocks[i].preds != g_cfg_cache.blocks[i].preds_buf)
                free(g_cfg_cache.blocks[i].preds);
            if (g_cfg_cache.blocks[i].succs != g_cfg_cache.blocks[i].succs_buf)
                free(g_cfg_cache.blocks[i].succs);
        }
    }

    size_t n = g->num;
    size_t need = n ? n : 1;
    if (need > g_cfg_cache_blocks_cap) {
        size_t nc = g_cfg_cache_blocks_cap ? g_cfg_cache_blocks_cap * 2 : 64;
        while (nc < need) nc *= 2;
        g_cfg_cache.blocks = xrealloc(g_cfg_cache.blocks, nc * sizeof(CFGBlock));
        g_cfg_cache_blocks_cap = nc;
    }
    g_cfg_cache.num = n;
    g_cfg_cache.cap = g_cfg_cache_blocks_cap;
    g_cfg_cache.entry = g->entry;
    for (size_t i = 0; i < n; i++) {
        const CFGBlock *src = &g->blocks[i];
        CFGBlock *dst = &g_cfg_cache.blocks[i];
        *dst = *src;
        dst->preds = dst->preds_buf;
        dst->succs = dst->succs_buf;
        if (src->num_preds <= 2) {
            for (size_t k = 0; k < src->num_preds; k++)
                dst->preds_buf[k] = src->preds[k];
            dst->cap_preds = 2;
        } else {
            dst->preds = xmalloc(src->cap_preds * sizeof(int));
            memcpy(dst->preds, src->preds, src->num_preds * sizeof(int));
            dst->cap_preds = src->cap_preds;
        }
        if (src->num_succs <= 2) {
            for (size_t k = 0; k < src->num_succs; k++)
                dst->succs_buf[k] = src->succs[k];
            dst->cap_succs = 2;
        } else {
            dst->succs = xmalloc(src->cap_succs * sizeof(int));
            memcpy(dst->succs, src->succs, src->num_succs * sizeof(int));
            dst->cap_succs = src->cap_succs;
        }
    }
    if (g->label_map && g->label_map_cap > 0) {
        if (g->label_map_cap > g_cfg_cache_lmap_alloc) {
            int nc = g_cfg_cache_lmap_alloc ? g_cfg_cache_lmap_alloc * 2 : 64;
            while (nc < g->label_map_cap) nc *= 2;
            g_cfg_cache.label_map = xrealloc(g_cfg_cache.label_map, (size_t)nc * sizeof(int));
            g_cfg_cache_lmap_alloc = nc;
        }
        g_cfg_cache.label_map_cap = g->label_map_cap;
        memcpy(g_cfg_cache.label_map, g->label_map, (size_t)g->label_map_cap * sizeof(int));
    } else {
        g_cfg_cache.label_map_cap = 0;
    }
    g_cfg_cache_valid = 1;
}

unsigned long g_cfg_analysis_gen = 1;

unsigned long cfg_analysis_generation(void) {
    return g_cfg_analysis_gen;
}

void cfg_build(CFG *g, const IRInstArray *insts) {
    if (cfg_sig_equal(insts)) {
        cfg_clone_from_cache(g);
        g->cache_gen = g_cfg_analysis_gen;
        return;
    }
    g_cfg_analysis_gen++;
    cfg_build_uncached(g, insts);
    cfg_sig_capture(insts);
    cfg_cache_store(g);
    g->cache_gen = g_cfg_analysis_gen;
}
