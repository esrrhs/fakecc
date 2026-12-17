#ifndef FAKECC_SCEV_H
#define FAKECC_SCEV_H

#include "fakecc/ir.h"

/* ------------------------------------------------------------------ */
/* Scalar Evolution & Final-Value Replacement (gcc -ftree-scev-cprop)  */
/*                                                                     */
/* Analyzes natural loops in flat SSA-with-COPY IR using Chains of     */
/* Recurrences (chrec: constants, loop invariants, 1st- and 2nd-order  */
/* affine recurrences, and pure expression trees over them), computes  */
/* exact overflow-safe iteration counts (niter) for <, <=, >, >=, !=,  */
/* == in signed/unsigned 32/64-bit arithmetic, replaces loop-exit      */
/* uses with closed-form expressions (subject to a cost model), and    */
/* eliminates dead side-effect-free finite loops.                      */
/* ------------------------------------------------------------------ */

/* Run -ftree-scev-cprop on a single function.
 * Returns 1 if the function IR was modified, 0 otherwise. */
int scev_cprop(IRFunction *fn);

#endif /* FAKECC_SCEV_H */
