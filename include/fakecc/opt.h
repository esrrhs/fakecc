#ifndef FAKECC_OPT_H
#define FAKECC_OPT_H

#include "fakecc/ir.h"

/* Optimize the IR module in place. Runs mem2reg (SSA promotion), constant
 * folding, dead code elimination, peephole, and value renumbering. Inserted
 * between ir_generate and codegen in the pipeline.
 *
 * `opt_level` 0 skips mem2reg, leaving scalars in their stack slots (like
 * `gcc -O0`); 1 and above run the full pipeline.
 *
 * `want_debug` only controls whether IR_DBG_VALUE markers tracking source
 * variables are emitted.  It must never change the generated code: debug
 * info describes whatever the optimizer decided, exactly as gcc keeps -g
 * orthogonal to -O. */
void opt(IRModule *ir, int opt_level, int want_debug);

/* -fprintf-return-value / -fno-fprintf-return-value override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_printf_return_value(int mode);
int opt_printf_return_value_enabled(void);

/* -fstdarg-opt / -fno-stdarg-opt override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_stdarg_opt(int mode);
int opt_stdarg_opt_enabled(void);

/* -fbranch-count-reg / -fno-branch-count-reg override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_branch_count_reg(int mode);
int opt_branch_count_reg_enabled(void);

/* -fbit-tests / -fno-bit-tests override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_bit_tests(int mode);
int opt_bit_tests_enabled(void);

/* -fira-share-spill-slots / -fno-ira-share-spill-slots override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ira_share_spill_slots(int mode);
int opt_ira_share_spill_slots_enabled(void);

/* -fira-share-save-slots / -fno-ira-share-save-slots override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ira_share_save_slots(int mode);
int opt_ira_share_save_slots_enabled(void);

/* -fira-hoist-pressure / -fno-ira-hoist-pressure override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ira_hoist_pressure(int mode);
int opt_ira_hoist_pressure_enabled(void);

/* -finline / -fno-inline override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on.
 * Like GCC, non-always_inline inlining never happens at -O0; -fno-inline
 * disables ordinary inline, static-heuristic and called-once inlining,
 * leaving only __attribute__((always_inline)) expansion. */
void opt_set_inline(int mode);
int opt_inline_enabled(void);

/* -ftree-builtin-call-dce / -fno-tree-builtin-call-dce override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_tree_builtin_call_dce(int mode);
int opt_tree_builtin_call_dce_enabled(void);

/* -fipa-modref / -fno-ipa-modref override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_modref(int mode);
int opt_ipa_modref_enabled(void);

/* -fipa-pure-const / -fno-ipa-pure-const override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_pure_const(int mode);
int opt_ipa_pure_const_enabled(void);

/* -fipa-reference / -fno-ipa-reference override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_reference(int mode);
int opt_ipa_reference_enabled(void);

/* -fipa-reference-addressable / -fno-ipa-reference-addressable override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_reference_addressable(int mode);
int opt_ipa_reference_addressable_enabled(void);

/* -fipa-profile / -fno-ipa-profile override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_profile(int mode);
int opt_ipa_profile_enabled(void);

/* -fshrink-wrap / -fno-shrink-wrap override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_shrink_wrap(int mode);
int opt_shrink_wrap_enabled(void);

/* -fshrink-wrap-separate / -fno-shrink-wrap-separate override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on.
 * Constrained by -fno-shrink-wrap (always disabled when shrink-wrap is off). */
void opt_set_shrink_wrap_separate(int mode);
int opt_shrink_wrap_separate_enabled(void);

/* -fcompare-elim / -fno-compare-elim override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_compare_elim(int mode);
int opt_compare_elim_enabled(void);

/* -fcprop-registers / -fno-cprop-registers override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_cprop_registers(int mode);
int opt_cprop_registers_enabled(void);

/* -fomit-frame-pointer / -fno-omit-frame-pointer override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_omit_frame_pointer(int mode);
int opt_omit_frame_pointer_enabled(void);

/* -fcombine-stack-adjustments / -fno-combine-stack-adjustments override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_combine_stack_adjustments(int mode);
int opt_combine_stack_adjustments_enabled(void);

/* -fdse / -fno-dse override (post-RA dead stack/spill store elimination):
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_dse(int mode);
int opt_dse_enabled(void);

/* -fif-conversion2 / -fno-if-conversion2 override (post-RA conditional exec):
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_if_conversion2(int mode);
int opt_if_conversion2_enabled(void);

/* -ffold-mem-offsets / -fno-fold-mem-offsets override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_fold_mem_offsets(int mode);
int opt_fold_mem_offsets_enabled(void);

/* -fwrapv / -fno-wrapv: signed integer arithmetic wraps on overflow.
 * When enabled, disables signed-overflow UB assumptions in loop opts. */
void opt_set_wrapv(int on);
int opt_wrapv_enabled(void);

/* -faggressive-loop-optimizations / -fno-aggressive-loop-optimizations:
 * -1 = default (enabled at -O1+ when -fwrapv is off, disabled at -O0),
 * 0 = off, 1 = on (still disabled when -fwrapv is active). */
void opt_set_aggressive_loop_optimizations(int mode);
int opt_aggressive_loop_optimizations_enabled(void);

/* -fivopts / -fno-ivopts override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ivopts(int mode);
int opt_ivopts_enabled(void);

/* -fsplit-wide-types / -fno-split-wide-types override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_split_wide_types(int mode);
int opt_split_wide_types_enabled(void);

/* -fipa-profile queries (valid after opt() ran on the module).
 * Return 1 if NAME is a cold / hot function: explicit attribute, or
 * inferred by interprocedural frequency propagation. */
int ipa_profile_is_cold(const char *name);
int ipa_profile_is_hot(const char *name);

/* -fmath-errno (default) / -fno-math-errno: may errno-setting math
 * builtins be assumed not to set errno? */
void opt_set_math_errno(int on);
int opt_math_errno(void);

/* -fmalloc-dce[=0|1|2] / -fno-malloc-dce override:
 * -1 = default (2 at -O1+, 0 at -O0), 0 = off, 1 = no-NULL-check DCE,
 * 2 = allow safe NULL-comparison DCE (GCC 16 -O1 default). */
void opt_set_malloc_dce(int mode);
int opt_malloc_dce_level(void);

/* -fallocation-dce / -fno-allocation-dce override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_allocation_dce(int mode);
int opt_allocation_dce_enabled(void);

/* -flifetime-dse[=0|1|2] / -fno-lifetime-dse override:
 * -1 = default (2 at -O1+, 0 at -O0), 0 = off, 1 = basic, 2 = full. */
void opt_set_lifetime_dse(int mode);
int opt_lifetime_dse_level(void);

/* -fstrict-aliasing / -fno-strict-aliasing override:
 * -1 = default (enabled at -O2+, disabled at -O0/-O1), 0 = off, 1 = on. */
void opt_set_strict_aliasing(int mode);
int opt_strict_aliasing_enabled(void);

/* -fipa-strict-aliasing / -fno-ipa-strict-aliasing override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on.
 * Effective when both -fstrict-aliasing and -fipa-strict-aliasing are on. */
void opt_set_ipa_strict_aliasing(int mode);
int opt_ipa_strict_aliasing_enabled(void);

/* -fipa-stack-alignment / -fno-ipa-stack-alignment override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_ipa_stack_alignment(int mode);
int opt_ipa_stack_alignment_enabled(void);
/* Query computed required stack alignment (8/16/32/64) for NAME after opt().
 * Returns 16 conservatively when disabled, external, indirect, or unknown. */
int ipa_fn_required_stack_align(const char *name);

/* -finline-atomics / -fno-inline-atomics override:
 * -1 = default (enabled at all -O levels, matching GCC), 0 = off, 1 = on. */
void opt_set_inline_atomics(int mode);
int opt_inline_atomics_enabled(void);

/* -ffunction-cse / -fno-function-cse override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_function_cse(int mode);
int opt_function_cse_enabled(void);

/* -fgcse-lm / -fno-gcse-lm override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_gcse_lm(int mode);
int opt_gcse_lm_enabled(void);

/* -freorder-blocks / -fno-reorder-blocks override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_reorder_blocks(int mode);
int opt_reorder_blocks_enabled(void);

/* -ftoplevel-reorder / -fno-toplevel-reorder override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_toplevel_reorder(int mode);
int opt_toplevel_reorder_enabled(void);

/* -fdefer-pop / -fno-defer-pop override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_defer_pop(int mode);
int opt_defer_pop_enabled(void);

/* -fsplit-ivs-in-unroller / -fno-split-ivs-in-unroller override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_split_ivs_in_unroller(int mode);
int opt_split_ivs_in_unroller_enabled(void);

/* -fschedule-fusion / -fno-schedule-fusion override:
 * -1 = default (enabled at -O1+, disabled at -O0), 0 = off, 1 = on. */
void opt_set_schedule_fusion(int mode);
int opt_schedule_fusion_enabled(void);

/* Table-driven GCC -O1 pass flags (-f<name> / -fno-<name>).
 * Default (-1): enabled at -O1+, disabled at -O0; 0 = off, 1 = on. */
typedef enum {
    OPT_PF_TREE_CCP = 0,
    OPT_PF_TREE_BIT_CCP,
    OPT_PF_TREE_COPY_PROP,
    OPT_PF_TREE_DCE,
    OPT_PF_TREE_DSE,
    OPT_PF_TREE_DOMINATOR_OPTS,
    OPT_PF_TREE_FORWPROP,
    OPT_PF_TREE_FRE,
    OPT_PF_TREE_LOOP_IM,
    OPT_PF_TREE_LOOP_IVCANON,
    OPT_PF_TREE_LOOP_OPTIMIZE,
    OPT_PF_TREE_CH,
    OPT_PF_TREE_PTA,
    OPT_PF_TREE_REASSOC,
    OPT_PF_TREE_SCEV_CPROP,
    OPT_PF_TREE_SINK,
    OPT_PF_TREE_SLSR,
    OPT_PF_TREE_SRA,
    OPT_PF_TREE_PHIPROP,
    OPT_PF_TREE_COALESCE_VARS,
    OPT_PF_TREE_TER,
    OPT_PF_SSA_PHIOPT,
    OPT_PF_SSA_BACKPROP,
    OPT_PF_THREAD_JUMPS,
    OPT_PF_MOVE_LOOP_INVARIANTS,
    OPT_PF_MOVE_LOOP_STORES,
    OPT_PF_FORWARD_PROPAGATE,
    OPT_PF_PEEPHOLE,
    OPT_PF_JUMP_TABLES,
    OPT_PF_EARLY_INLINING,
    OPT_PF_INLINE_FUNCTIONS_CALLED_ONCE,
    OPT_PF_GUESS_BRANCH_PROBABILITY,
    OPT_PF_DCE,
    OPT_PF_IF_CONVERSION,
    OPT_PF_COUNT
} OptPassFlag;

void opt_set_level(int opt_level);
int opt_get_level(void);
void opt_set_pass_flag(OptPassFlag flag, int mode);
int opt_pass_flag_enabled(OptPassFlag flag);
int opt_parse_pass_flag(const char *arg);
const char *opt_pass_flag_name(OptPassFlag flag);

/* -ffreestanding / -fhosted: freestanding implies -fno-builtin. */
void opt_set_freestanding(int on);

#endif /* FAKECC_OPT_H */
