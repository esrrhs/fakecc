#ifndef FAKECC_PREDICT_H
#define FAKECC_PREDICT_H

#include "fakecc/cfg.h"
#include "fakecc/ir.h"
#include <stddef.h>

/* Static branch prediction + block frequencies (gcc -fguess-branch-probability).
 *
 * Probabilities and frequencies use a fixed-point base of BR_PROB_BASE so
 * stage2 self-host remains byte-identical (no floating point). */

#define BR_PROB_BASE 10000
#define PROB_EVEN (BR_PROB_BASE / 2)

typedef struct {
    size_t nblocks;
    /* succ_prob[b][i] = probability of edge blocks[b] -> succs[i], in
     * [0, BR_PROB_BASE].  For each block with successors the row sums to
     * exactly BR_PROB_BASE. */
    int **succ_prob;
    int *succ_prob_flat;
    /* Relative execution frequency; entry block is BR_PROB_BASE. */
    int *block_freq;
} BranchProfile;

/* Compute edge probabilities (Wu-Larus / gcc predict.cc heuristics with
 * Dempster-Shafer combination) and iterate block frequencies to a
 * deterministic fixed point. */
void branch_profile_compute(BranchProfile *bp, const CFG *cfg,
                            const IRFunction *fn);

void branch_profile_free(BranchProfile *bp);

/* -fipa-profile: 1 if a direct call to NAME targets a cold function
 * (explicit __attribute__((cold)) or inferred unlikely-executed). */
int ipa_profile_callee_is_cold(const char *name);

/* Probability of the edge from block `from` to successor index `si`. */
int branch_profile_edge_prob(const BranchProfile *bp, size_t from, size_t si);

#endif /* FAKECC_PREDICT_H */
