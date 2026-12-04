#include "fakecc/cfg.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

static void cfg_init(CFG *g) {
    g->blocks = NULL;
    g->num = 0;
    g->cap = 0;
    g->entry = 0;
    g->label_map = NULL;
    g->label_map_cap = 0;
}

static CFGBlock *cfg_new_block(CFG *g, size_t start) {
    if (g->num >= g->cap) {
        size_t old_cap = g->cap;
        g->cap = g->cap ? g->cap * 2 : 16;
        CFGBlock *old_blocks = g->blocks;
        g->blocks = xrealloc(g->blocks, g->cap * sizeof(CFGBlock));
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
    free(g->blocks);
    free(g->label_map);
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

void cfg_build(CFG *g, const IRInstArray *insts) {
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
    g->cap = est;
    g->blocks = xmalloc(g->cap * sizeof(CFGBlock));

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
        g->label_map = xmalloc((size_t)g->label_map_cap * sizeof(int));
        for (int l = 0; l < g->label_map_cap; l++) g->label_map[l] = -1;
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

int *cfg_rpo(const CFG *g) {
    size_t n = g->num;
    if (n == 0) return NULL;

    char *visited = calloc(n, 1);
    if (!visited) return NULL;

    int *postorder = xmalloc(n * sizeof(int));
    size_t po_len = 0;

    /* Iterative DFS stacks: one for block ids, one for next-succ indices */
    int *stack_blocks = xmalloc(n * sizeof(int));
    size_t *stack_next = xmalloc(n * sizeof(size_t));
    size_t stack_len = 0;

    /* Push entry block */
    stack_blocks[0] = g->entry;
    stack_next[0] = 0;
    stack_len = 1;
    visited[g->entry] = 1;

    while (stack_len > 0) {
        int b = stack_blocks[stack_len - 1];
        size_t ci = stack_next[stack_len - 1];
        CFGBlock *blk = &g->blocks[b];

        /* Find next unvisited successor */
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
            /* All successors processed — add to postorder */
            postorder[po_len++] = b;
            stack_len--;
        }
    }

    free(visited);
    free(stack_blocks);
    free(stack_next);

    /* Build RPO: rpo[block_id] = position in reverse-postorder traversal.
     * Entry block (last in postorder) gets RPO 0 — required by domtree
     * intersect (idom must have a smaller RPO).
     * Unreachable blocks get RPO = INT_MAX so any comparison sorts them last. */
    int *rpo = xmalloc(n * sizeof(int));
    for (size_t i = 0; i < n; i++) rpo[i] = 0x7fffffff;
    for (size_t i = 0; i < po_len; i++)
        rpo[postorder[po_len - 1 - i]] = (int)i;
    free(postorder);

    return rpo;
}
