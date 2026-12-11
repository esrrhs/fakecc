#ifndef FAKECC_REGALLOC_H
#define FAKECC_REGALLOC_H

#include "fakecc/ir.h"

/* ------------------------------------------------------------------ */
/* x86-64 register encoding                                            */
/*                                                                      */
/* The register numbers below serve double duty:                        */
/*   - As indices into the allocator (0..REG_ALLOCATABLE-1)             */
/*   - As x86-64 ModRM register codes (bits 0-2) for the low 8 regs,    */
/*     with bits 3+ used to set REX.B / REX.R for high 8 regs (r8-r15).*/
/* ------------------------------------------------------------------ */

typedef enum {
    REG_RAX = 0,
    REG_RCX = 1,
    REG_RDX = 2,
    REG_RBX = 3,
    REG_RSP = 4,       /* reserved — never allocated */
    REG_RBP = 5,       /* reserved — frame pointer */
    REG_RSI = 6,
    REG_RDI = 7,
    REG_R8  = 8,
    REG_R9  = 9,
    REG_R10 = 10,
    REG_R11 = 11,
    REG_R12 = 12,
    REG_R13 = 13,
    REG_R14 = 14,
    REG_R15 = 15,
    REG_NONE = -1,
} Reg;

/* Registers available for allocation (GP file).
 *
 * Excluded (reserved for codegen scratch / ABI / frame):
 *   RAX  — return value + comparison/arith staging
 *   RCX  — 2nd operand staging + shift count
 *   RDX  — division high / comparison output staging
 *   RSP  — stack pointer
 *   RBP  — frame pointer
 *   R14/R15 — reserved for future extension
 *
 * By keeping RAX/RCX/RDX out of the allocation pool we guarantee that
 * codegen's two-source register staging can never collide with an
 * allocated value's home register. */
#define REG_ALLOCATABLE  9

/* The subset of allocatable registers that the allocator actually uses. */
static const int ALLOCATABLE_REGS[REG_ALLOCATABLE] = {
    REG_RSI, REG_RDI,
    REG_R8,  REG_R9,  REG_R10, REG_R11,
    REG_RBX, REG_R12, REG_R13
};

/* Caller-saved mask over ALLOCATABLE_REGS indices: RSI/RDI/R8/R9/R10/R11
 * are indices 0..5. Values live across a call may not occupy these. */
#define GP_CALLER_SAVED_MASK  0x3Fu

/* ------------------------------------------------------------------ */
/* XMM register file (SSE/AVX scalar)                                  */
/*                                                                      */
/* Encoded 0-15 matching native XMM ModRM register codes (bits 0-2 in  */
/* ModRM, bit 3 via REX.B / REX.R for xmm8-xmm15). All XMM registers   */
/* are caller-saved under SysV AMD64, so the forbid-mask forbids every  */
/* allocatable XMM color for values live across a call — they spill.    */
/*                                                                      */
/* XMM14/XMM15 are reserved as codegen scratch (analogous to RAX/RCX   */
/* for the GP file): the allocator never hands them out, and codegen    */
/* freely clobbers them when staging SSE operations.                     */
/* ------------------------------------------------------------------ */

#define REG_XMM_ALLOCATABLE  14

/* Allocatable XMM registers: xmm0 .. xmm13. */
static const int XMM_ALLOCATABLE_REGS[REG_XMM_ALLOCATABLE] = {
    /* xmm0 .. xmm13 */
     0,  1,  2,  3,  4,  5,  6,  7,
     8,  9, 10, 11, 12, 13
};

/* Scratch XMM registers used by codegen for staging (never allocated). */
#define XMM_SCRATCH0  14
#define XMM_SCRATCH1  15

/* Every allocatable XMM register is caller-saved → forbid all colors. */
#define XMM_CALLER_SAVED_MASK  ((1u << REG_XMM_ALLOCATABLE) - 1u)

/* ------------------------------------------------------------------ */
/* Register allocation result                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    int *reg;              /* reg[v] = allocated register, or REG_NONE if spilled */
    int *spill_slot;       /* spill slot index (0, 1, ...), meaningful
                              only when reg[v] == REG_NONE */
    int num_spill_slots;   /* total number of spill slots needed */
    int num_values;        /* fn->next_value_id — number of SSA values */
    int stack_size;        /* total stack allocation (16-byte aligned) for spills */
    /* remat[v] != 0: rematerialize instead of spill-reload.
     * 4 = movl imm32, 8 = mov imm64 (remat_imm = bits).
     * 1 = lea remat_base[v] + remat_imm (ADD(param,imm) sole call-arg).
     * 2 = lea/GOT of IR_GADDR (remat_base = defining inst index; x86-64
     *     local non-TLS globals only — codegen remats PC32 lea at uses).
     * 3 = stack-incoming PARAM (remat_imm = rbp+16+8*k). */
    unsigned char *remat;
    int64_t *remat_imm;
    int *remat_base;       /* PARAM SSA id for remat==1; GADDR def idx for 2 */
} RAResult;

/* ------------------------------------------------------------------ */
/* Target register-class configuration                                  */
/*                                                                      */
/* The allocation algorithm is architecture neutral; each backend       */
/* supplies the physical register file through this descriptor.         */
/* ------------------------------------------------------------------ */

typedef struct {
    const int *regs;        /* native register codes, color 0..nregs-1 */
    int         nregs;      /* allocatable registers; must be <= 32 */
    unsigned    caller_saved; /* bitmask of caller-saved colors */
    int         spill_bytes;  /* spill slot size for one value of this class */
    int         exclude_16byte_ld; /* 1 = width-16 float-class values live on a
                                    * special stack path (x86 x87 long double)
                                    * and must NOT take a SIMD color */
} RaRegClass;

typedef struct {
    RaRegClass gp;
    RaRegClass simd;
} RaRegClasses;

/* GP/SIMD register classes for the current compilation target. */
const RaRegClasses *ra_classes_current(void);

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* Allocate GP registers for all non-float SSA values in the function.
 *
 * Runs liveness analysis, builds the SSA interference graph (chordal)
 * over GP-class values, computes a perfect elimination ordering via MCS,
 * and greedily colors the graph.  Values that cannot be colored are
 * spilled to the stack.
 *
 * The function's IR is NOT modified — only a mapping from value ids to
 * registers is produced.  Codegen reads this mapping to emit efficient
 * register-to-register instructions.
 *
 * Returns: a malloc'd RAResult.  Must be freed by ra_result_free().
 *          Returns NULL if the function has no instructions.  */
RAResult *reg_alloc(const IRFunction *fn);

/* Allocate XMM registers for all float SSA values in the function.
 *
 * Same algorithm as reg_alloc but restricted to values flagged
 * value_is_float==1, colored from the XMM register file.  GP-class
 * values are ignored (they never occupy XMM regs).  The result is
 * stored separately (fn->ra_xmm) and consulted by codegen for every
 * is_float instruction.
 *
 * Returns NULL if the function has no float SSA values. */
RAResult *reg_alloc_xmm(const IRFunction *fn);

/* Free a RAResult returned by reg_alloc() or reg_alloc_xmm(). */
void ra_result_free(RAResult *ra);

/* When non-zero, x86-64 GP allocation reserves R11 as a pure codegen
 * scratch (matching RAX/RCX/RDX): it is never an SSA home.  Set per
 * function when it calls va_arg so pointers promoted by mem2reg and live
 * across an inline va_arg sequence cannot be parked in R11. */
void ra_set_reserve_va_scratch(int on);

/* When non-zero (-O1), enable the wider x86-64 GP register file (adding
 * callee-saved R14/R15) and -O1 allocator heuristics (precise COPY liveness,
 * copy/param biased coloring).  -O0 leaves it off so the historical -O0
 * register set and codegen stream stay unchanged. */
void ra_set_o1_mode(int on);
void ra_set_o2_mode(int on);
/* Optional IR module for O1 remat decisions (local GADDR). */
void ra_set_module(const IRModule *ir);
void ra_set_callee_clobbers(const char **names, const uint32_t *gp_masks,
                            const uint32_t *xmm_masks, int count);

#endif /* FAKECC_REGALLOC_H */
