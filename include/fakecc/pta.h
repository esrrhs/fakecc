#ifndef FAKECC_PTA_H
#define FAKECC_PTA_H

#include "fakecc/ir.h"
#include <stddef.h>
#include <stdint.h>

/* Andersen inclusion-based, flow-insensitive points-to analysis
 * (gcc -ftree-pta / tree-ssa-structalias.cc). */

enum {
    PTA_LOC_ANYTHING  = 0,
    PTA_LOC_NONLOCAL  = 1,
    PTA_LOC_ESCAPED   = 2,
    PTA_LOC_FIRST_OBJ = 3
};

typedef enum {
    PTA_OBJ_SPECIAL  = 0, /* ANYTHING / NONLOCAL / ESCAPED */
    PTA_OBJ_ALLOCA   = 1, /* stack IR_ALLOCA / IR_DYN_ALLOCA / MEMORY IR_PARAM */
    PTA_OBJ_GLOBAL   = 2, /* distinct non-weak non-aliased IR_GADDR / IR_GADDR_TLS */
    PTA_OBJ_HEAP     = 3, /* fresh malloc/calloc/aligned_alloc/... call site */
    PTA_OBJ_RESTRICT = 4  /* IR_PARAM with is_restrict */
} PtaObjKind;

typedef struct PtaCalleeInfo {
    int is_pure;              /* no stores / write side effects */
    int is_const;             /* no memory reads or writes */
    int no_escape;            /* 1 if callee cannot escape any pointer arg */
    int has_escape_bits;      /* 1 if escape_param_bits is valid per-param */
    uint32_t escape_param_bits;/* params 0..31 whose pointer value may escape/return */
    uint32_t write_param_bits;/* params 0..31 whose pointees may be written */
    uint32_t read_param_bits; /* params 0..31 whose pointees may be read */
    int writes_unknown;       /* 1 if callee may write unknown memory */
    int reads_unknown;        /* 1 if callee may read unknown memory */
} PtaCalleeInfo;

typedef int (*PtaCalleeQueryFn)(void *ctx, const char *name, PtaCalleeInfo *out);

#define PTA_MAX_LOCS 512
#define PTA_WORDS    8

typedef struct PtaSet {
    uint64_t w[PTA_WORDS];
} PtaSet;

typedef struct PtaLocInfo {
    PtaObjKind kind;
    IRValue ssa_id;     /* alloca/dyn_alloca/call/param SSA id, or -1 */
    const char *gname;  /* global name for PTA_OBJ_GLOBAL, else NULL */
} PtaLocInfo;

typedef struct PtaResult {
    int valid;                  /* 0 = bailed out (conservative fallback) */
    int nv;                     /* fn->next_value_id */
    int nlocs;                  /* number of abstract locations (<= PTA_MAX_LOCS) */
    int nwords;                 /* active 64-bit words: (nlocs + 63) / 64 */
    PtaLocInfo *locs;           /* [nlocs] */
    PtaSet *pt;                 /* [nv] points-to set per SSA value */
    PtaSet *loc_pt;             /* [nlocs] deref points-to set per location */
    PtaSet escaped;             /* bitset of escaped concrete locations */
    PtaSet external_mask;       /* ANYTHING | NONLOCAL | ESCAPED | GLOBAL | RESTRICT | escaped */
    PtaSet global_mask;         /* all PTA_OBJ_GLOBAL locs */
    PtaSet restrict_mask;       /* all PTA_OBJ_RESTRICT locs */
    PtaSet nontrap_mask;        /* all PTA_OBJ_ALLOCA | PTA_OBJ_GLOBAL locs */
    int *alloca_loc;            /* [nv] alloca SSA id -> loc id, or -1 */
    PtaCalleeQueryFn callee_fn; /* optional IPA modref/pure-const callback */
    void *callee_ctx;
} PtaResult;

void pta_build(PtaResult *pta, const IRModule *ir, const IRFunction *fn,
               PtaCalleeQueryFn callee_fn, void *callee_ctx);
void pta_free(PtaResult *pta);

/* Core queries (return 1 conservatively if !pta || !pta->valid). */
int pta_may_alias(const PtaResult *pta, IRValue p1, IRValue p2);
int pta_may_alias_mem(const PtaResult *pta,
                      int obj_kind1, IRValue base1, const char *gname1, IRValue ptr1,
                      int obj_kind2, IRValue base2, const char *gname2, IRValue ptr2);
int pta_escapes(const PtaResult *pta, IRValue ptr);
int pta_alloca_escapes(const PtaResult *pta, IRValue alloca_id);
int pta_points_only_nontrap(const PtaResult *pta, IRValue ptr);
int pta_call_may_clobber(const PtaResult *pta, const IRModule *ir,
                         const IRInst *call,
                         int obj_kind, IRValue base, const char *gname, IRValue ptr);
int pta_call_may_read(const PtaResult *pta, const IRModule *ir,
                      const IRInst *call,
                      int obj_kind, IRValue base, const char *gname, IRValue ptr);

#endif /* FAKECC_PTA_H */
