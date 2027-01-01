#include "fakecc/predict.h"
#include "fakecc/opt.h"
#include "fakecc/domtree.h"
#include "fakecc/common.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/* gcc predict.def hitrates, scaled to BR_PROB_BASE                    */
/* HITRATE(V) = (V * BASE + 50) / 100                                  */
/* ------------------------------------------------------------------ */

#define HITRATE(v) (((v) * BR_PROB_BASE + 50) / 100)

#ifndef PROB_EVEN
#define PROB_EVEN            (BR_PROB_BASE / 2)
#endif
#define PROB_VERY_UNLIKELY   (BR_PROB_BASE / 2000 - 1)
#define PROB_VERY_LIKELY     (BR_PROB_BASE - PROB_VERY_UNLIKELY)

#define PROB_LOOP_CONTINUE   HITRATE(89)   /* PRED_LOOP_EXIT */
#define PROB_POINTER         HITRATE(70)   /* ptr != NULL */
#define PROB_OPCODE_POS      HITRATE(59)   /* >=0 / >0 likely */
#define PROB_OPCODE_NE       HITRATE(66)   /* != likely */
#define PROB_FP              HITRATE(90)   /* FP NE / ordered bias */
#define PROB_EARLY_RET_CONT  HITRATE(66)   /* continue vs early return */
#define PROB_CONST_RET_CONT  HITRATE(65)
#define PROB_NEG_RET_CONT    HITRATE(98)
#define PROB_NULL_RET_CONT   HITRATE(71)

/* Cap relative frequencies so int64_t accumulators stay safe and the
 * fixed-point iteration remains deterministic across hosts. */
#define FREQ_MAX ((int64_t)BR_PROB_BASE * 100000)
#define FREQ_ITERS_MAX 64

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int clamp_prob(int p) {
    if (p < 0) return 0;
    if (p > BR_PROB_BASE) return BR_PROB_BASE;
    return p;
}

/* Dempster-Shafer combination of two probabilities of the same event
 * (gcc combine_predictions_for_bb). */
static int ds_combine(int a, int b) {
    int64_t d = (int64_t)a * b
              + (int64_t)(BR_PROB_BASE - a) * (BR_PROB_BASE - b);
    if (d == 0)
        return PROB_EVEN;
    return (int)((((int64_t)a) * b * BR_PROB_BASE + d / 2) / d);
}

static void build_defs(const IRFunction *fn, int *udef, char *is_const,
                       int64_t *cval) {
    int nv = fn->next_value_id;
    for (int i = 0; i < nv; i++) {
        udef[i] = -1;
        is_const[i] = 0;
        cval[i] = 0;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->dst < 0 || in->dst >= nv) continue;
        /* Last def wins for non-SSA residuals; mem2reg keeps SSA. */
        udef[in->dst] = (int)i;
        if (in->op == IR_CONST && !in->is_float) {
            is_const[in->dst] = 1;
            cval[in->dst] = in->imm;
        }
    }
}

/* Peel COPY/ZEXT/SEXT/TRUNC/BITCAST to the root defining opcode. */
static const IRInst *root_def(const IRFunction *fn, const int *udef, IRValue v,
                              int max_depth) {
    int nv = fn->next_value_id;
    for (int d = 0; d < max_depth; d++) {
        if (v < 0 || v >= nv || udef[v] < 0) return NULL;
        const IRInst *in = &fn->insts.data[udef[v]];
        if (in->op == IR_COPY || in->op == IR_ZEXT || in->op == IR_SEXT
            || in->op == IR_TRUNC || in->op == IR_BITCAST) {
            v = in->a;
            continue;
        }
        return in;
    }
    return NULL;
}

static int looks_like_pointer_d(const IRFunction *fn, const int *udef,
                                 IRValue v, int depth) {
    if (depth <= 0) return 0;
    const IRInst *r = root_def(fn, udef, v, 6);
    if (!r) return 0;
    switch (r->op) {
    case IR_ADDR: case IR_GADDR: case IR_GADDR_TLS: case IR_FADDR:
    case IR_LADDR: case IR_ALLOCA: case IR_DYN_ALLOCA:
    case IR_FRAME_ADDR: case IR_RETURN_ADDR:
    case IR_LOAD_PTR:
        return 1;
    case IR_ADD: case IR_SUB:
        /* pointer ± integer: check each operand with a hard depth bound so
         * residual non-SSA cycles cannot blow the stack. */
        if (looks_like_pointer_d(fn, udef, r->a, depth - 1)) return 1;
        if (looks_like_pointer_d(fn, udef, r->b, depth - 1)) return 1;
        return 0;
    default:
        return 0;
    }
}

static int looks_like_pointer(const IRFunction *fn, const int *udef, IRValue v) {
    return looks_like_pointer_d(fn, udef, v, 8);
}

static int is_cold_call_name(const char *name) {
    if (!name) return 0;
    if (strcmp(name, "abort") == 0) return 1;
    if (strcmp(name, "exit") == 0) return 1;
    if (strcmp(name, "_exit") == 0) return 1;
    if (strcmp(name, "__builtin_abort") == 0) return 1;
    if (strcmp(name, "__builtin_trap") == 0) return 1;
    if (strcmp(name, "__builtin_unreachable") == 0) return 1;
    if (strcmp(name, "__builtin_exit") == 0) return 1;
    return 0;
}

/* Block looks like an error/cold sink: noreturn-style call, or a sole
 * return of a constant error / null / negative value. */
static int block_is_cold_sink_d(const IRFunction *fn, const CFG *cfg, int bid,
                                const int *udef, const char *is_const,
                                const int64_t *cval, int *ret_kind, int depth) {
    /* ret_kind: 0=none, 1=any return, 2=const, 3=null/0, 4=negative */
    if (ret_kind) *ret_kind = 0;
    if (bid < 0 || (size_t)bid >= cfg->num || depth > 4) return 0;
    const CFGBlock *b = &cfg->blocks[bid];
    int saw_cold_call = 0;
    int saw_return = 0;
    int rk = 0;
    for (size_t i = b->start; i < b->end; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CALL) {
            if (is_cold_call_name(in->call_name))
                saw_cold_call = 1;
            /* gcc PRED_COLD_FUNCTION: paths leading to a call of a cold
             * function (explicit __attribute__((cold)) or inferred by
             * -fipa-profile) are unlikely. */
            else if (in->call_callee < 0
                     && ipa_profile_callee_is_cold(in->call_name))
                saw_cold_call = 1;
        } else if (in->op == IR_RETURN) {
            saw_return = 1;
            rk = 1;
            if (in->a < 0) {
                rk = 3; /* bare return / void-ish */
            } else if (in->a < fn->next_value_id && is_const[in->a]) {
                rk = 2;
                if (cval[in->a] == 0) rk = 3;
                else if (cval[in->a] < 0) rk = 4;
            }
        }
    }
    if (ret_kind) *ret_kind = rk;
    if (saw_cold_call) return 1;
    /* BR-only block: follow a single unconditional successor a few steps. */
    if (!saw_return && b->end > b->start) {
        const IRInst *last = &fn->insts.data[b->end - 1];
        if (last->op == IR_BR && b->num_succs == 1) {
            return block_is_cold_sink_d(fn, cfg, b->succs[0], udef, is_const,
                                        cval, ret_kind, depth + 1);
        }
    }
    return 0;
}

static int block_is_cold_sink(const IRFunction *fn, const CFG *cfg, int bid,
                              const int *udef, const char *is_const,
                              const int64_t *cval, int *ret_kind) {
    return block_is_cold_sink_d(fn, cfg, bid, udef, is_const, cval, ret_kind, 0);
}

static int edge_to_backedge(const DomTree *dt, int from, int to) {
    /* Natural-loop back edge: destination dominates source. */
    return domtree_dominates(dt, to, from);
}

/* Classify CBR true-edge probability.  succs[0]=true, succs[1]=false when
 * both exist (cfg_build link order). */
static int predict_cbr_true_prob(const IRFunction *fn, const CFG *cfg,
                                 const DomTree *dt, const int *udef,
                                 const char *is_const, const int64_t *cval,
                                 size_t blk) {
    const CFGBlock *b = &cfg->blocks[blk];
    if (b->end == 0 || b->num_succs == 0) return PROB_EVEN;
    const IRInst *cbr = &fn->insts.data[b->end - 1];
    if (cbr->op != IR_CBR) return PROB_EVEN;

    int true_s = b->succs[0];
    int false_s = (b->num_succs >= 2) ? b->succs[1] : b->succs[0];

    /* ---- FIRST_MATCH predictors (gcc predict.def order) ---- */

    /* __builtin_expect: stored as br_prob_pct on the compare (1..101). */
    {
        IRValue cond = cbr->a;
        if (cond >= 0 && cond < fn->next_value_id && udef[cond] >= 0) {
            const IRInst *d = &fn->insts.data[udef[cond]];
            if (d->br_prob_pct > 0) {
                int p = d->br_prob_pct - 1;
                return clamp_prob(p * BR_PROB_BASE / 100);
            }
        }
    }

    /* Noreturn / trap / cold call sink. */
    {
        int t_cold = block_is_cold_sink(fn, cfg, true_s, udef, is_const, cval,
                                        NULL);
        int f_cold = block_is_cold_sink(fn, cfg, false_s, udef, is_const, cval,
                                        NULL);
        if (t_cold && !f_cold) return PROB_VERY_UNLIKELY;
        if (f_cold && !t_cold) return PROB_VERY_LIKELY;
    }

    /* Loop exit: continue edge is likely (HITRATE 89). */
    {
        int t_be = edge_to_backedge(dt, (int)blk, true_s);
        int f_be = edge_to_backedge(dt, (int)blk, false_s);
        if (t_be && !f_be) return PROB_LOOP_CONTINUE;
        if (f_be && !t_be) return BR_PROB_BASE - PROB_LOOP_CONTINUE;
        /* Extra exit from inside a loop (neither edge is the latch backedge,
         * but one successor leaves a natural loop of the other): treat the
         * edge that jumps to a block not dominated by the loop header of a
         * backedge from this block's other succ as the exit.  Covered when
         * the header compare's false path exits — handled above when the
         * latch is the backedge. */
    }

    /* ---- Dempster-Shafer combination of remaining heuristics ---- */
    int combined = PROB_EVEN;
    int any = 0;

    IRValue cond = cbr->a;
    const IRInst *cmp = NULL;
    if (cond >= 0 && cond < fn->next_value_id && udef[cond] >= 0)
        cmp = &fn->insts.data[udef[cond]];

    /* Bare pointer truthiness (e.g. if (!p) / if (p) lowered directly to
     * IR_CBR(p, non_null, null)): treat non-NULL as likely (PROB_POINTER). */
    if (cond >= 0 && cond < fn->next_value_id
        && (!cmp || (cmp->op != IR_EQ && cmp->op != IR_NE && cmp->op != IR_LT
                     && cmp->op != IR_LE && cmp->op != IR_GT && cmp->op != IR_GE))
        && looks_like_pointer(fn, udef, cond)) {
        combined = any ? ds_combine(combined, PROB_POINTER) : PROB_POINTER;
        any = 1;
    }

    if (cmp && !cmp->is_float) {
        int ca = (cmp->a >= 0 && cmp->a < fn->next_value_id && is_const[cmp->a]);
        int cb = (cmp->b >= 0 && cmp->b < fn->next_value_id && is_const[cmp->b]);
        int64_t k = 0;
        int has_k = 0;
        IRValue other = -1;
        if (ca && !cb) { has_k = 1; k = cval[cmp->a]; other = cmp->b; }
        else if (cb && !ca) { has_k = 1; k = cval[cmp->b]; other = cmp->a; }

        /* Pointer vs NULL (const 0). */
        if (has_k && k == 0 && other >= 0 && looks_like_pointer(fn, udef, other)) {
            int p;
            if (cmp->op == IR_NE) p = PROB_POINTER;
            else if (cmp->op == IR_EQ) p = BR_PROB_BASE - PROB_POINTER;
            else p = -1;
            if (p >= 0) {
                combined = any ? ds_combine(combined, p) : p;
                any = 1;
            }
        }

        /* Opcode nonequal: == unlikely, != likely (also vs non-zero const). */
        if (cmp->op == IR_EQ || cmp->op == IR_NE) {
            int p = (cmp->op == IR_NE) ? PROB_OPCODE_NE
                                       : (BR_PROB_BASE - PROB_OPCODE_NE);
            combined = any ? ds_combine(combined, p) : p;
            any = 1;
        }

        /* Opcode positive: compare against 0 with relational ops. */
        if (has_k && k == 0) {
            int p = -1;
            /* Predict that values are non-negative / positive more often. */
            if (cmp->op == IR_GE || cmp->op == IR_GT) p = PROB_OPCODE_POS;
            else if (cmp->op == IR_LT || cmp->op == IR_LE)
                p = BR_PROB_BASE - PROB_OPCODE_POS;
            if (p >= 0) {
                combined = any ? ds_combine(combined, p) : p;
                any = 1;
            }
        }
    }

    /* FP compare: equality is rare (is_unsigned encodes LT..NE). */
    if (cmp && cmp->op == IR_FCMP) {
        int kind = cmp->is_unsigned;
        int p = -1;
        if (kind == 4) p = BR_PROB_BASE - PROB_FP; /* EQ unlikely */
        else if (kind == 5) p = PROB_FP;           /* NE likely */
        if (p >= 0) {
            combined = any ? ds_combine(combined, p) : p;
            any = 1;
        }
    }

    /* Early / const / null / negative return heuristics. */
    {
        int rk_t = 0, rk_f = 0;
        int t_ret = 0, f_ret = 0;
        block_is_cold_sink(fn, cfg, true_s, udef, is_const, cval, &rk_t);
        block_is_cold_sink(fn, cfg, false_s, udef, is_const, cval, &rk_f);
        {
            const CFGBlock *tb = &cfg->blocks[true_s];
            const CFGBlock *fb = &cfg->blocks[false_s];
            if (tb->end > tb->start
                && fn->insts.data[tb->end - 1].op == IR_RETURN) t_ret = 1;
            if (fb->end > fb->start
                && fn->insts.data[fb->end - 1].op == IR_RETURN) f_ret = 1;
            if (!t_ret && rk_t > 0) t_ret = 1;
            if (!f_ret && rk_f > 0) f_ret = 1;
        }
        if (t_ret != f_ret) {
            int p_cont = PROB_EARLY_RET_CONT;
            if (t_ret && rk_t == 4) p_cont = PROB_NEG_RET_CONT;
            else if (f_ret && rk_f == 4) p_cont = PROB_NEG_RET_CONT;
            else if (t_ret && rk_t == 3) p_cont = PROB_NULL_RET_CONT;
            else if (f_ret && rk_f == 3) p_cont = PROB_NULL_RET_CONT;
            else if (t_ret && rk_t == 2) p_cont = PROB_CONST_RET_CONT;
            else if (f_ret && rk_f == 2) p_cont = PROB_CONST_RET_CONT;
            int p = t_ret ? (BR_PROB_BASE - p_cont) : p_cont;
            combined = any ? ds_combine(combined, p) : p;
            any = 1;
        }
    }

    if (!any) return PROB_EVEN;
    return clamp_prob(combined);
}

/* Normalize a row of successor probabilities to sum exactly to BASE. */
static void normalize_row(int *row, size_t n) {
    if (n == 0) return;
    if (n == 1) { row[0] = BR_PROB_BASE; return; }
    int64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        if (row[i] < 0) row[i] = 0;
        sum += row[i];
    }
    if (sum <= 0) {
        int each = BR_PROB_BASE / (int)n;
        int rem = BR_PROB_BASE - each * (int)n;
        for (size_t i = 0; i < n; i++)
            row[i] = each + (i == 0 ? rem : 0);
        return;
    }
    int64_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        int64_t v = (row[i] * (int64_t)BR_PROB_BASE) / sum;
        row[i] = (int)v;
        acc += v;
    }
    /* Fix rounding residue on the largest entry for determinism. */
    if (acc != BR_PROB_BASE) {
        size_t best = 0;
        for (size_t i = 1; i < n; i++)
            if (row[i] > row[best]) best = i;
        row[best] += (int)(BR_PROB_BASE - acc);
        if (row[best] < 0) row[best] = 0;
    }
}

static void assign_even(int *row, size_t n) {
    if (n == 0) return;
    int each = BR_PROB_BASE / (int)n;
    int rem = BR_PROB_BASE - each * (int)n;
    for (size_t i = 0; i < n; i++)
        row[i] = each + (i == 0 ? rem : 0);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void branch_profile_free(BranchProfile *bp) {
    if (!bp) return;
    free(bp->succ_prob);
    free(bp->succ_prob_flat);
    free(bp->block_freq);
    bp->succ_prob = NULL;
    bp->succ_prob_flat = NULL;
    bp->block_freq = NULL;
    bp->nblocks = 0;
}

int branch_profile_edge_prob(const BranchProfile *bp, size_t from, size_t si) {
    if (!bp || from >= bp->nblocks || !bp->succ_prob || !bp->succ_prob[from])
        return 0;
    return bp->succ_prob[from][si];
}

void branch_profile_compute(BranchProfile *bp, const CFG *cfg,
                            const IRFunction *fn) {
    memset(bp, 0, sizeof(*bp));
    size_t n = cfg->num;
    bp->nblocks = n;
    if (n == 0 || !fn) return;

    size_t total_edges = 0;
    for (size_t b = 0; b < n; b++)
        total_edges += cfg->blocks[b].num_succs;

    bp->succ_prob = xmalloc(n * sizeof(int *));
    bp->succ_prob_flat = total_edges
                         ? xmalloc(total_edges * sizeof(int))
                         : NULL;
    bp->block_freq = xmalloc(n * sizeof(int));
    memset(bp->block_freq, 0, n * sizeof(int));

    size_t off = 0;
    for (size_t b = 0; b < n; b++) {
        size_t ns = cfg->blocks[b].num_succs;
        if (ns == 0) {
            bp->succ_prob[b] = NULL;
        } else {
            bp->succ_prob[b] = bp->succ_prob_flat + off;
            off += ns;
            assign_even(bp->succ_prob[b], ns);
        }
    }

    if (!opt_pass_flag_enabled(OPT_PF_GUESS_BRANCH_PROBABILITY)) {
        for (size_t b = 0; b < n; b++) bp->block_freq[b] = BR_PROB_BASE;
        return;
    }

    int nv = fn->next_value_id;
    if (nv < 0) nv = 0;
    int *udef = xmalloc((size_t)(nv ? nv : 1) * sizeof(int));
    char *is_const = xmalloc((size_t)(nv ? nv : 1));
    int64_t *cval = xmalloc((size_t)(nv ? nv : 1) * sizeof(int64_t));
    build_defs(fn, udef, is_const, cval);

    DomTree dt;
    domtree_build_idom(&dt, cfg);

    for (size_t b = 0; b < n; b++) {
        const CFGBlock *blk = &cfg->blocks[b];
        size_t ns = blk->num_succs;
        if (ns == 0) continue;
        int *row = bp->succ_prob[b];
        if (blk->end <= blk->start) {
            assign_even(row, ns);
            continue;
        }
        const IRInst *term = &fn->insts.data[blk->end - 1];
        if (term->op == IR_CBR && ns >= 1) {
            int tp = predict_cbr_true_prob(fn, cfg, &dt, udef, is_const, cval, b);
            if (ns == 1) {
                row[0] = BR_PROB_BASE;
            } else {
                /* succs[0] = true, succs[1] = false (cfg_build order). */
                row[0] = clamp_prob(tp);
                row[1] = BR_PROB_BASE - row[0];
                for (size_t i = 2; i < ns; i++) row[i] = 0;
                normalize_row(row, ns);
            }
        } else if (term->op == IR_BR_TABLE) {
            assign_even(row, ns);
        } else if (term->op == IR_BR || term->op == IR_JMP_PTR) {
            assign_even(row, ns);
        } else {
            assign_even(row, ns);
        }
    }

    /* ---- Block frequencies: integer iterative dataflow (RPO) ---- */
    static int   *g_bp_rpo;
    static int   *g_bp_order;
    static size_t g_bp_cap;
    if (n > g_bp_cap) {
        size_t nc = g_bp_cap ? g_bp_cap * 2 : 128;
        while (nc < n) nc *= 2;
        g_bp_rpo   = xrealloc(g_bp_rpo, nc * sizeof(int));
        g_bp_order = xrealloc(g_bp_order, nc * sizeof(int));
        g_bp_cap   = nc;
    }
    int *rpo = g_bp_rpo;
    int *order = g_bp_order;
    cfg_rpo_into(cfg, rpo);
    size_t nreach = 0;
    for (size_t i = 0; i < n; i++) order[i] = -1;
    if (rpo) {
        for (size_t b = 0; b < n; b++) {
            if (rpo[b] >= 0 && (size_t)rpo[b] < n) {
                order[rpo[b]] = (int)b;
                if ((size_t)rpo[b] >= nreach) nreach = (size_t)rpo[b] + 1;
            }
        }
    }
    if (nreach == 0) {
        for (size_t b = 0; b < n; b++) order[b] = (int)b;
        nreach = n;
    }

    for (size_t b = 0; b < n; b++) bp->block_freq[b] = 0;
    bp->block_freq[cfg->entry] = BR_PROB_BASE;

    for (int iter = 0; iter < FREQ_ITERS_MAX; iter++) {
        int changed = 0;
        for (size_t oi = 0; oi < nreach; oi++) {
            int b = order[oi];
            if (b < 0 || (size_t)b >= n) continue;
            if (b == cfg->entry) {
                if (bp->block_freq[b] != BR_PROB_BASE) {
                    bp->block_freq[b] = BR_PROB_BASE;
                    changed = 1;
                }
                continue;
            }
            int64_t sum = 0;
            const CFGBlock *blk = &cfg->blocks[b];
            for (size_t pi = 0; pi < blk->num_preds; pi++) {
                int p = blk->preds[pi];
                if (p < 0 || (size_t)p >= n) continue;
                const CFGBlock *pb = &cfg->blocks[p];
                for (size_t si = 0; si < pb->num_succs; si++) {
                    if (pb->succs[si] != b) continue;
                    int ep = bp->succ_prob[p] ? bp->succ_prob[p][si] : 0;
                    sum += (int64_t)bp->block_freq[p] * ep;
                }
            }
            /* Truncating division keeps hosts deterministic. */
            int64_t nf = sum / BR_PROB_BASE;
            if (nf > FREQ_MAX) nf = FREQ_MAX;
            if (nf < 0) nf = 0;
            if ((int)nf != bp->block_freq[b]) {
                bp->block_freq[b] = (int)nf;
                changed = 1;
            }
        }
        if (!changed) break;
    }

    /* Ensure every reachable block has at least frequency 1 so spill
     * weighting never zeroes out a live use. */
    for (size_t oi = 0; oi < nreach; oi++) {
        int b = order[oi];
        if (b >= 0 && (size_t)b < n && bp->block_freq[b] <= 0)
            bp->block_freq[b] = 1;
    }
    bp->block_freq[cfg->entry] = BR_PROB_BASE;

    domtree_free(&dt);
    free(udef);
    free(is_const);
    free(cval);
}
