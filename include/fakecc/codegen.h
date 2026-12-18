#ifndef FAKECC_CODEGEN_H
#define FAKECC_CODEGEN_H

#include "fakecc/emit.h"
#include "fakecc/ir.h"
#include "fakecc/cfg.h"
#include "fakecc/domtree.h"

/* Generate x86-64 machine code from IR into out.
 * When `want_debug` is non-zero, records PC↔line mappings and variable
 * locations on `out` for later DWARF emission. */
void codegen(const IRModule *ir, EmitModule *out, int want_debug);

/* x86_64 code model (-mcmodel=).  0 = small (default), 1 = kernel
 * (negative 2GiB / higher-half). */
void codegen_set_code_model(int kernel);
int  codegen_code_model_is_kernel(void);
void codegen_set_o1_mode(int on);
int  codegen_is_o1_mode(void);
/* GCC -fauto-inc-dec / -fno-auto-inc-dec control:
 *   mode < 0: default (enabled when opt_level >= 1)
 *   mode == 0: force disabled
 *   mode > 0: force enabled */
void codegen_set_auto_inc_dec(int mode);
int  codegen_auto_inc_dec_enabled(void);

/* Shared dominator-tree shrink-wrapping solver (GCC shrink-wrap.cc algorithm).
 * Computes the lowest common dominator P > 0 of all blocks with need[b] != 0,
 * hoists P out of any CFG cycle (loop) so P executes at most once, ensures P
 * dominates every block reachable from P (path-uniqueness invariant), and
 * requires at least one reachable early return outside P's wrapped region.
 * Returns 1 and fills *out_prolog_block and in_wrap[0..cfg->num-1] on success,
 * or 0 if shrink-wrapping is not applicable. */
int shrink_wrap_solve(const CFG *cfg, const DomTree *dt,
                      const char *need, const char *has_ret,
                      int *out_prolog_block, char *in_wrap);

#endif /* FAKECC_CODEGEN_H */
