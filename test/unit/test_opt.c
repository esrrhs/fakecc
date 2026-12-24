#include "fakecc/opt.h"
#include "fakecc/regalloc.h"
#include "fakecc/cfg.h"
#include "fakecc/predict.h"
#include "fakecc/domtree.h"
#include "fakecc/common.h"
#include "fakecc/codegen.h"
#include "fakecc/emit.h"
#include "fakecc/lexer.h"
#include "fakecc/parser.h"
#include "fakecc/sema.h"
#include "fakecc/target.h"
#include "test_framework.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- helpers to construct IRModule with one function ---- */

static IRFunction *module_add_fn(IRModule *m, int next_value_id) {
    if (m->functions.len >= m->functions.cap) {
        m->functions.cap = m->functions.cap ? m->functions.cap * 2 : 4;
        m->functions.data = realloc(m->functions.data,
                                     m->functions.cap * sizeof(IRFunction));
        if (!m->functions.data) exit(1);
    }
    IRFunction *fn = &m->functions.data[m->functions.len++];
    memset(fn, 0, sizeof(*fn));
    fn->name = NULL;
    fn->insts.data = NULL;
    fn->insts.len = 0;
    fn->insts.cap = 0;
    fn->next_value_id = next_value_id;
    fn->loc = (SourceLoc){NULL, 0, 0};
    return fn;
}

static void push_inst(IRInstArray *a, IROpcode op, IRValue dst,
                      IRValue arg1, IRValue arg2, int imm) {
    if (a->len >= a->cap) {
        a->cap = a->cap ? a->cap * 2 : 16;
        a->data = realloc(a->data, a->cap * sizeof(IRInst));
        if (!a->data) exit(1);
    }
    IRInst inst;
    memset(&inst, 0, sizeof(inst));
    inst.op = op; inst.dst = dst; inst.a = arg1; inst.b = arg2;
    inst.c = -1; inst.d = -1;
    inst.imm = imm; inst.width = 8; inst.call_callee = -1;
    a->data[a->len++] = inst;
}

#define PUSH(op, dst, a1, a2, imm) push_inst(&fn->insts, (op), (dst), (a1), (a2), (imm))

/* Count instructions with a given opcode. */
static int count_op(const IRInstArray *insts, IROpcode op) {
    int c = 0;
    for (size_t i = 0; i < insts->len; i++)
        if (insts->data[i].op == op) c++;
    return c;
}

/* ================================================================ */
/* Test: opt() eliminates ALLOCA/STORE/LOAD                         */
/* ================================================================ */

static void test_opt_reduces_alloca(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 3);

    /* int x = 42; return x;
     *   ALLOCA dst=0; CONST dst=1=42; STORE a=0,b=1; LOAD dst=2,a=0; RETURN a=2 */
    PUSH(IR_ALLOCA, 0, -1, -1, 0);
    PUSH(IR_CONST,  1, -1, -1, 42);
    PUSH(IR_STORE, -1,  0,  1, 0);
    PUSH(IR_LOAD,   2,  0, -1, 0);
    PUSH(IR_RETURN, -1,  2, -1, 0);

    opt(&mod, 1, 0);

    /* After opt: no ALLOCA, STORE, or LOAD remain. */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ALLOCA), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_STORE), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_LOAD), 0);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: opt() folds return-of-constant                             */
/* ================================================================ */

static void test_opt_folds_return(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 3);

    /* int x = 5; return x;
     *   ALLOCA dst=0; CONST dst=1=5; STORE a=0,b=1; LOAD dst=2,a=0; RETURN a=2 */
    PUSH(IR_ALLOCA, 0, -1, -1, 0);
    PUSH(IR_CONST,  1, -1, -1, 5);
    PUSH(IR_STORE, -1,  0,  1, 0);
    PUSH(IR_LOAD,   2,  0, -1, 0);
    PUSH(IR_RETURN, -1,  2, -1, 0);

    opt(&mod, 1, 0);

    /* After opt: RETURN should reference the CONST 5 directly.
     * mem2reg turns LOAD→COPY from the CONST; constfold/peephole eliminate the
     * intermediate COPY, so RETURN a should be the CONST's dst (1). */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ALLOCA), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_STORE), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_LOAD), 0);

    /* The CONST 5 and RETURN should remain. */
    int found_const5 = 0, found_ret = 0;
    IRValue const5_dst = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_CONST && inst->imm == 5) {
            found_const5 = 1;
            const5_dst = inst->dst;
        }
        if (inst->op == IR_RETURN) {
            /* RETURN should reference the CONST directly or a COPY of it. */
            T_ASSERT(inst->a == const5_dst || count_op(&fn->insts, IR_COPY) > 0);
            found_ret = 1;
        }
    }
    T_ASSERT(found_const5);
    T_ASSERT(found_ret);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: opt() eliminates dead code                                 */
/* ================================================================ */

static void test_opt_eliminates_dead(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 5);

    /* int y = 42;       (dead — y never used)
     * int z = 3 + 4;    (dead — z never used)
     * return 10;
     *
     * ALLOCA dst=0; ALLOCA dst=1;
     * CONST dst=2=42; STORE a=0,b=2;      -- dead
     * CONST dst=3=3; CONST dst=4=4;
     * ADD dst=5,a=3,b=4; STORE a=1,b=5;   -- dead
     * CONST dst=6=10; RETURN a=6 */
    PUSH(IR_ALLOCA, 0, -1, -1, 0);
    PUSH(IR_ALLOCA, 1, -1, -1, 0);
    PUSH(IR_CONST,  2, -1, -1, 42);
    PUSH(IR_STORE, -1,  0,  2, 0);
    PUSH(IR_CONST,  3, -1, -1, 3);
    PUSH(IR_CONST,  4, -1, -1, 4);
    PUSH(IR_ADD,    5,  3,  4, 0);
    PUSH(IR_STORE, -1,  1,  5, 0);
    PUSH(IR_CONST,  6, -1, -1, 10);
    PUSH(IR_RETURN, -1,  6, -1, 0);

    opt(&mod, 1, 0);

    /* mem2reg eliminates ALLOCA/STORE/LOAD.
     * The dead value (ADD dst=5 and CONST dst=2) should be eliminated by DCE.
     * The peephole might fold 3+4→7, but that's still dead and gets removed. */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ALLOCA), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_STORE), 0);

    /* Only essential instructions remain: CONST 10, RETURN. */
    /* The ADD (dst=5) should be gone since its result is unused. */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ADD), 0);

    /* CONST 42 should be gone (it was only stored, never loaded, and
     * mem2reg eliminated the store as dead; then DCE removed the CONST
     * since its dst is unused). */
    int found_const42 = 0;
    for (size_t i = 0; i < fn->insts.len; i++)
        if (fn->insts.data[i].op == IR_CONST && fn->insts.data[i].imm == 42)
            found_const42 = 1;
    T_ASSERT(!found_const42);

    /* CONST 10 and RETURN must survive. */
    T_ASSERT(count_op(&fn->insts, IR_CONST) >= 1);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_RETURN), 1);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: opt() is idempotent — opt(opt(fn)) == opt(fn)              */
/* ================================================================ */

/* Serialize a function's instructions to a string for comparison.
 * Format: "op dst a b imm" per line. */
static char *serialize_insts(const IRInstArray *insts) {
    /* Worst-case: ~80 chars per inst */
    size_t buf_sz = insts->len * 80 + 1;
    char *buf = malloc(buf_sz);
    if (!buf) return NULL;
    buf[0] = '\0';
    size_t off = 0;
    for (size_t i = 0; i < insts->len; i++) {
        IRInst *inst = &insts->data[i];
        int n = snprintf(buf + off, buf_sz - off,
                         "%d %d %d %d\n",
                         (int)inst->op, (int)inst->dst,
                         (int)inst->a, (int)inst->b);
        if (n < 0 || (size_t)n >= buf_sz - off) break;
        off += (size_t)n;
    }
    return buf;
}

static void test_opt_idempotent(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 3);

    /* int x = 5; return x; */
    PUSH(IR_ALLOCA, 0, -1, -1, 0);
    PUSH(IR_CONST,  1, -1, -1, 5);
    PUSH(IR_STORE, -1,  0,  1, 0);
    PUSH(IR_LOAD,   2,  0, -1, 0);
    PUSH(IR_RETURN, -1,  2, -1, 0);

    opt(&mod, 1, 0);

    /* Serialize after first opt. */
    char *s1 = serialize_insts(&fn->insts);
    T_ASSERT(s1 != NULL);

    /* Second opt should not change anything. */
    opt(&mod, 1, 0);
    char *s2 = serialize_insts(&fn->insts);
    T_ASSERT(s2 != NULL);

    /* Compare — they should be identical. */
    T_ASSERT_STR_EQ(s1, s2);

    free(s1);
    free(s2);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: opt() on function with no allocas (just const/return)      */
/* ================================================================ */

static void test_opt_no_allocas(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 3);

    /* return 1 + 2; →  CONST 0=1; CONST 1=2; ADD 2,0,1; RETURN 2 */
    PUSH(IR_CONST,  0, -1, -1, 1);
    PUSH(IR_CONST,  1, -1, -1, 2);
    PUSH(IR_ADD,    2,  0,  1, 0);
    PUSH(IR_RETURN, -1,  2, -1, 0);

    opt(&mod, 1, 0);

    /* After constfold: 1+2 → 3.  After DCE: CONST 0 and CONST 1 may be
     * eliminated if unused.  The ADD becomes CONST 3. */
    T_ASSERT(fn->insts.len >= 2);

    /* RETURN should exist. */
    int found_ret = 0, found_const3 = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *inst = &fn->insts.data[i];
        if (inst->op == IR_RETURN) found_ret = 1;
        if (inst->op == IR_CONST && inst->imm == 3) found_const3 = 1;
    }
    T_ASSERT(found_ret);
    T_ASSERT(found_const3);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 GVN eliminates duplicate ops across signed/unsigned    */
/* ================================================================ */

static void test_opt_o1_gvn_cse(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 6);
    fn->name = xstrdup("gvn_test");

    PUSH(IR_PARAM,  0, -1, -1, 0);
    PUSH(IR_CONST,  1, -1, -1, 160);
    PUSH(IR_MUL,    2,  0,  1, 0);
    fn->insts.data[fn->insts.len - 1].is_unsigned = 0;
    PUSH(IR_CONST,  3, -1, -1, 160);
    PUSH(IR_MUL,    4,  0,  3, 0);
    fn->insts.data[fn->insts.len - 1].is_unsigned = 1;
    PUSH(IR_ADD,    5,  2,  4, 0);
    PUSH(IR_RETURN, -1, 5, -1, 0);

    opt(&mod, 1, 0);

    /* Both MULs have the same bit result and must be merged by GVN. */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_MUL), 1);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_RETURN), 1);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 LICM hoists loop-invariant arithmetic                  */
/* ================================================================ */

static void test_opt_o1_licm(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("licm_test");

    /* int f(int n, int k) {
     *   int s = 0, i = 0;
     *   while (i < n) { s += k * 7; i++; }
     *   return s;
     * } */
    PUSH(IR_PARAM,  0, -1, -1, 0); /* n */
    PUSH(IR_PARAM,  1, -1, -1, 1); /* k */
    PUSH(IR_ALLOCA, 2, -1, -1, 0); /* s */
    PUSH(IR_ALLOCA, 3, -1, -1, 0); /* i */
    PUSH(IR_CONST,  4, -1, -1, 0);
    PUSH(IR_STORE, -1,  2,  4, 0);
    PUSH(IR_STORE, -1,  3,  4, 0);
    PUSH(IR_LABEL, -1, -1, -1, 0); /* L0: header */
    PUSH(IR_LOAD,   5,  3, -1, 0); /* i */
    PUSH(IR_LT,     6,  5,  0, 0); /* i < n */
    PUSH(IR_CBR,   -1,  6, -1, 1); /* true -> L1, false -> L2 */
    fn->insts.data[fn->insts.len - 1].b = 2;
    PUSH(IR_LABEL, -1, -1, -1, 1); /* L1: body */
    PUSH(IR_CONST,  7, -1, -1, 7);
    PUSH(IR_MUL,    8,  1,  7, 0); /* k * 7 (loop invariant) */
    PUSH(IR_LOAD,   9,  2, -1, 0); /* s */
    PUSH(IR_ADD,   10,  9,  8, 0);
    PUSH(IR_STORE, -1,  2, 10, 0);
    PUSH(IR_CONST, 11, -1, -1, 1);
    PUSH(IR_ADD,   12,  5, 11, 0);
    PUSH(IR_STORE, -1,  3, 12, 0);
    PUSH(IR_BR,    -1, -1, -1, 0);
    PUSH(IR_LABEL, -1, -1, -1, 2); /* L2: exit */
    PUSH(IR_LOAD,  13,  2, -1, 0);
    PUSH(IR_RETURN, -1, 13, -1, 0);

    opt(&mod, 1, 0);

    /* Find the hoisted IR_MUL and confirm it appears before the loop header
     * (first backward-branch target label). */
    int mul_pos = -1, loop_hdr_pos = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_MUL && mul_pos < 0)
            mul_pos = (int)i;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_BR || in->op == IR_CBR) {
            int targets[2] = { (int)in->imm, (in->op == IR_CBR) ? (int)in->b : -1 };
            for (int t = 0; t < 2; t++) {
                if (targets[t] < 0) continue;
                for (size_t j = 0; j < i; j++) {
                    if (fn->insts.data[j].op == IR_LABEL && fn->insts.data[j].imm == targets[t]) {
                        if (loop_hdr_pos < 0 || (int)j < loop_hdr_pos)
                            loop_hdr_pos = (int)j;
                    }
                }
            }
        }
    }
    T_ASSERT(mul_pos >= 0);
    T_ASSERT(loop_hdr_pos >= 0);
    T_ASSERT(mul_pos < loop_hdr_pos);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 if-conversion lowers simple triangle to IR_SELECT      */
/* ================================================================ */

static void test_opt_o1_if_convert(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 8);
    fn->name = xstrdup("ifconv_test");

    /* int f(int a, int b) { int r = a; if (a < b) r = b; return r; } */
    PUSH(IR_PARAM,  0, -1, -1, 0);
    PUSH(IR_PARAM,  1, -1, -1, 1);
    PUSH(IR_ALLOCA, 2, -1, -1, 0);
    PUSH(IR_STORE, -1,  2,  0, 0);
    PUSH(IR_LT,     3,  0,  1, 0);
    PUSH(IR_CBR,   -1,  3, -1, 0);
    fn->insts.data[fn->insts.len - 1].b = 1;
    PUSH(IR_LABEL, -1, -1, -1, 0);
    PUSH(IR_STORE, -1,  2,  1, 0);
    PUSH(IR_BR,    -1, -1, -1, 1);
    PUSH(IR_LABEL, -1, -1, -1, 1);
    PUSH(IR_LOAD,   4,  2, -1, 0);
    PUSH(IR_RETURN, -1, 4, -1, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_SELECT), 1);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_CBR), 0);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 additive reassociation combines chained constants      */
/* ================================================================ */

static void test_opt_o1_reassoc_add(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 6);
    fn->name = xstrdup("reassoc_test");

    /* return (x + 10) + 20 -> x + 30 */
    PUSH(IR_PARAM,  0, -1, -1, 0);
    PUSH(IR_CONST,  1, -1, -1, 10);
    PUSH(IR_ADD,    2,  0,  1, 0);
    PUSH(IR_CONST,  3, -1, -1, 20);
    PUSH(IR_ADD,    4,  2,  3, 0);
    PUSH(IR_RETURN, -1, 4, -1, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ADD), 1);
    int found_30 = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_CONST && fn->insts.data[i].imm == 30)
            found_30 = 1;
    }
    T_ASSERT(found_30);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 SROA promotes union float<->int bit-punning to BITCAST */
/* ================================================================ */

static void test_opt_o1_sroa_bitcast(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 4);
    fn->name = xstrdup("sroa_bitcast_test");
    fn->value_meta_cap = 4;
    fn->value_width = xmalloc(4 * sizeof(int));
    fn->value_is_unsigned = xmalloc(4 * sizeof(int));
    fn->value_is_float = xmalloc(4 * sizeof(int));
    for (int i = 0; i < 4; i++) {
        fn->value_width[i] = 8;
        fn->value_is_unsigned[i] = 0;
        fn->value_is_float[i] = 0;
    }
    fn->value_is_float[0] = 1;

    /* union { double d; long long i; } u; u.d = p0; return u.i; */
    PUSH(IR_PARAM,     0, -1, -1, 0);
    fn->insts.data[fn->insts.len - 1].is_float = 1;
    fn->insts.data[fn->insts.len - 1].width = 8;
    PUSH(IR_ALLOCA,    1, -1, -1, 1);
    fn->insts.data[fn->insts.len - 1].alloca_bytes = 8;
    PUSH(IR_ADDR,      2,  1, -1, 0);
    PUSH(IR_STORE_PTR,-1,  2,  0, 0);
    fn->insts.data[fn->insts.len - 1].is_float = 1;
    fn->insts.data[fn->insts.len - 1].width = 8;
    PUSH(IR_LOAD_PTR,  3,  2, -1, 0);
    fn->insts.data[fn->insts.len - 1].is_float = 0;
    fn->insts.data[fn->insts.len - 1].width = 8;
    PUSH(IR_RETURN,   -1,  3, -1, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_ALLOCA), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_BITCAST), 1);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 static helper inlining + constant folding              */
/* ================================================================ */

static void test_opt_o1_inline_static(void) {
    IRModule mod;
    ir_module_init(&mod);

    IRFunction *callee = module_add_fn(&mod, 3);
    callee->name = xstrdup("helper_add1");
    callee->is_static = 1;
    callee->ret_width = 8;
    push_inst(&callee->insts, IR_PARAM,  0, -1, -1, 0);
    push_inst(&callee->insts, IR_CONST,  1, -1, -1, 1);
    push_inst(&callee->insts, IR_ADD,    2,  0,  1, 0);
    push_inst(&callee->insts, IR_RETURN,-1,  2, -1, 0);

    IRFunction *caller = module_add_fn(&mod, 3);
    caller->name = xstrdup("caller_fn");
    caller->ret_width = 8;
    push_inst(&caller->insts, IR_CONST,  0, -1, -1, 41);
    push_inst(&caller->insts, IR_CALL,   1, -1, -1, 0);
    IRInst *ci = &caller->insts.data[caller->insts.len - 1];
    ci->call_name = xstrdup("helper_add1");
    ci->call_nargs = 1;
    ci->call_args = xmalloc(sizeof(IRValue));
    ci->call_args[0] = 0;
    push_inst(&caller->insts, IR_RETURN,-1,  1, -1, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&caller->insts, IR_CALL), 0);
    int found_42 = 0;
    for (size_t i = 0; i < caller->insts.len; i++) {
        if (caller->insts.data[i].op == IR_CONST && caller->insts.data[i].imm == 42)
            found_42 = 1;
    }
    T_ASSERT(found_42);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 IR_SELECT constant-condition and identity folding      */
/* ================================================================ */

static void test_opt_o1_select_fold(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 5);
    fn->name = xstrdup("sel_fold");

    /* SELECT(p0, p0, p1) -> p0 */
    PUSH(IR_PARAM,  0, -1, -1, 0);
    PUSH(IR_PARAM,  1, -1, -1, 1);
    PUSH(IR_SELECT, 2,  0,  0, 0);
    fn->insts.data[fn->insts.len - 1].c = 1;
    PUSH(IR_RETURN,-1,  2, -1, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_SELECT), 0);

    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 diamond if-convert where both arms assign same value   */
/* Regression test for fuzz seed267: tv == fv != pv must still emit */
/* COPY(pv, tv) instead of dropping pv's definition.                */
/* ================================================================ */

static void test_opt_o1_if_convert_diamond_same_val(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 5);
    fn->name = xstrdup("ifconv_diamond_same");
    fn->value_meta_cap = 8;
    fn->value_width = xmalloc(8 * sizeof(int));
    fn->value_is_unsigned = xmalloc(8 * sizeof(int));
    fn->value_is_float = xmalloc(8 * sizeof(int));
    for (int i = 0; i < 8; i++) {
        fn->value_width[i] = 8;
        fn->value_is_unsigned[i] = 0;
        fn->value_is_float[i] = 0;
    }

    /* t is multi-def, so trivial-phi copyprop cannot forward pv -> t.
     * Both diamond arms assign that same t. if-convert must keep a def of
     * the join value (COPY pv, t); dropping it leaves RETURN's operand dead. */
    PUSH(IR_PARAM,  0, -1, -1, 0); /* cond */
    PUSH(IR_PARAM,  1, -1, -1, 1);
    PUSH(IR_COPY,   3,  1, -1, 0); /* t = p1 */
    PUSH(IR_PARAM,  2, -1, -1, 2);
    PUSH(IR_COPY,   3,  2, -1, 0); /* t = p2 (second def) */
    PUSH(IR_CBR,   -1,  0,  2, 1);
    PUSH(IR_LABEL, -1, -1, -1, 1);
    PUSH(IR_COPY,   4,  3, -1, 0); /* pv = t */
    PUSH(IR_BR,    -1, -1, -1, 3);
    PUSH(IR_LABEL, -1, -1, -1, 2);
    PUSH(IR_COPY,   4,  3, -1, 0); /* pv = t */
    PUSH(IR_BR,    -1, -1, -1, 3);
    PUSH(IR_LABEL, -1, -1, -1, 3);
    PUSH(IR_RETURN,-1,  4, -1, 0);

    opt(&mod, 1, 0);

    IRValue ret_v = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_RETURN) ret_v = fn->insts.data[i].a;
    }
    T_ASSERT(ret_v >= 0);
    int ret_defined = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].dst == ret_v) ret_defined = 1;
    }
    T_ASSERT(ret_defined);

    ir_module_free(&mod);
}


/* ================================================================ */
/* Tests: -ftree-scev-cprop (Scalar Evolution & Final-Value Repl)   */
/* ================================================================ */

static void scev_init_meta(IRFunction *fn, int cap, int w, int uns) {
    fn->sret_value = -1;
    fn->value_meta_cap = cap;
    fn->value_width = xmalloc((size_t)cap * sizeof(int));
    fn->value_is_unsigned = xmalloc((size_t)cap * sizeof(int));
    fn->value_is_float = xmalloc((size_t)cap * sizeof(int));
    for (int i = 0; i < cap; i++) {
        fn->value_width[i] = w;
        fn->value_is_unsigned[i] = uns;
        fn->value_is_float[i] = 0;
    }
}

static void scev_push(IRFunction *fn, IROpcode op, IRValue dst,
                      IRValue a1, IRValue a2, int64_t imm, int w, int uns) {
    push_inst(&fn->insts, op, dst, a1, a2, 0);
    IRInst *in = &fn->insts.data[fn->insts.len - 1];
    in->imm = imm;
    in->width = w;
    in->is_unsigned = uns;
}

#define SPUSH(op, dst, a1, a2, imm, w, uns) \
    scev_push(fn, (op), (dst), (a1), (a2), (imm), (w), (uns))

/* Positive 1: constant-bound accumulator loop folds completely to CONST.
 *   s = 5; i = 0; while (i < 10) { s += 3; i += 1; } return s;  -> 35 */
static void test_opt_o1_scev_const_acc(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("scev_const_acc");
    fn->next_label_id = 5;
    scev_init_meta(fn, 18, 4, 0);

    SPUSH(IR_CONST,  8, -1, -1, 0,  4, 0); /* c0 = 0 */
    SPUSH(IR_CONST,  9, -1, -1, 5,  4, 0); /* c5 = 5 */
    SPUSH(IR_COPY,   0,  8, -1, 0,  4, 0); /* i = 0 */
    SPUSH(IR_COPY,   1,  9, -1, 0,  4, 0); /* s = 5 */
    SPUSH(IR_CONST,  2, -1, -1, 10, 4, 0); /* lim = 10 */
    SPUSH(IR_CONST,  3, -1, -1, 1,  4, 0); /* step_i = 1 */
    SPUSH(IR_CONST,  4, -1, -1, 3,  4, 0); /* step_s = 3 */
    SPUSH(IR_BR,    -1, -1, -1, 1,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1,  0, 0); /* header */
    SPUSH(IR_LT,     5,  0,  2, 0,  4, 0); /* i < 10 */
    SPUSH(IR_CBR,   -1,  5,  3, 2,  0, 0); /* T->body(2), F->exit(3) */
    SPUSH(IR_LABEL, -1, -1, -1, 2,  0, 0); /* body/latch */
    SPUSH(IR_ADD,    6,  1,  4, 0,  4, 0); /* s_next = s + 3 */
    SPUSH(IR_ADD,    7,  0,  3, 0,  4, 0); /* i_next = i + 1 */
    SPUSH(IR_COPY,   1,  6, -1, 0,  4, 0); /* s = s_next */
    SPUSH(IR_COPY,   0,  7, -1, 0,  4, 0); /* i = i_next */
    SPUSH(IR_BR,    -1, -1, -1, 1,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3,  0, 0); /* exit */
    SPUSH(IR_RETURN,-1,  1, -1, 0,  0, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_CBR), 0);
    int found35 = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_RETURN) {
            IRValue rv = fn->insts.data[i].a;
            for (size_t j = 0; j < fn->insts.len; j++) {
                if (fn->insts.data[j].op == IR_CONST
                    && fn->insts.data[j].dst == rv
                    && fn->insts.data[j].imm == 35)
                    found35 = 1;
            }
        }
    }
    T_ASSERT(found35);
    ir_module_free(&mod);
}

/* Positive 2: variable-bound 2nd-order chrec (sum += i) eliminates loop. */
static void test_opt_o1_scev_var_tri(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("scev_var_tri");
    fn->next_label_id = 5;
    scev_init_meta(fn, 18, 4, 0);

    SPUSH(IR_PARAM,  2, -1, -1, 0, 4, 0); /* n = p0 */
    SPUSH(IR_CONST,  8, -1, -1, 0, 4, 0); /* c0 = 0 */
    SPUSH(IR_COPY,   0,  8, -1, 0, 4, 0); /* i = 0 */
    SPUSH(IR_COPY,   1,  8, -1, 0, 4, 0); /* s = 0 */
    SPUSH(IR_CONST,  3, -1, -1, 1, 4, 0); /* step = 1 */
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1, 0, 0); /* header */
    SPUSH(IR_LT,     5,  0,  2, 0, 4, 0); /* i < n */
    SPUSH(IR_CBR,   -1,  5,  3, 2, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 2, 0, 0); /* body */
    SPUSH(IR_ADD,    6,  1,  0, 0, 4, 0); /* s_next = s + i */
    SPUSH(IR_ADD,    7,  0,  3, 0, 4, 0); /* i_next = i + 1 */
    SPUSH(IR_COPY,   1,  6, -1, 0, 4, 0);
    SPUSH(IR_COPY,   0,  7, -1, 0, 4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3, 0, 0); /* exit */
    SPUSH(IR_RETURN,-1,  1, -1, 0, 0, 0);

    opt(&mod, 1, 0);

    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    int has_back_edge = 0;
    for (size_t b = 0; b < cfg.num; b++) {
        for (size_t s = 0; s < cfg.blocks[b].num_succs; s++) {
            int h = cfg.blocks[b].succs[s];
            if (h >= 0 && domtree_dominates(&dt, h, (int)b))
                has_back_edge = 1;
        }
    }
    domtree_free(&dt);
    cfg_free(&cfg);
    T_ASSERT_EQ_INT(has_back_edge, 0);
    ir_module_free(&mod);
}

/* Negative 1: unsigned LE with UINT_MAX (infinite wrap) must NOT be folded. */
static void test_opt_o1_scev_unsafe_le_umax(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("scev_unsafe_le_umax");
    fn->next_label_id = 5;
    scev_init_meta(fn, 18, 4, 1);

    SPUSH(IR_PARAM,  8, -1, -1, 0, 4, 1); /* start = p0 */
    SPUSH(IR_CONST,  9, -1, -1, 0, 4, 1);
    SPUSH(IR_COPY,   0,  8, -1, 0, 4, 1); /* i = start */
    SPUSH(IR_COPY,   1,  9, -1, 0, 4, 1); /* s = 0 */
    SPUSH(IR_CONST,  2, -1, -1, (int64_t)0xFFFFFFFFULL, 4, 1);
    SPUSH(IR_CONST,  3, -1, -1, 1, 4, 1);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LE,     5,  0,  2, 0, 4, 1);
    SPUSH(IR_CBR,   -1,  5,  3, 2, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 2, 0, 0);
    SPUSH(IR_ADD,    6,  1,  3, 0, 4, 1);
    SPUSH(IR_ADD,    7,  0,  3, 0, 4, 1);
    SPUSH(IR_COPY,   1,  6, -1, 0, 4, 1);
    SPUSH(IR_COPY,   0,  7, -1, 0, 4, 1);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3, 0, 0);
    SPUSH(IR_RETURN,-1,  1, -1, 0, 0, 0);

    opt(&mod, 1, 0);

    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 1);
    ir_module_free(&mod);
}

/* Negative 2: loop with volatile STORE_PTR side effect must NOT be deleted. */
static void test_opt_o1_scev_preserve_side_effect(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("scev_side_eff");
    fn->next_label_id = 5;
    scev_init_meta(fn, 18, 4, 0);
    fn->value_width[8] = 8;

    SPUSH(IR_PARAM,  8, -1, -1, 0, 8, 1); /* ptr = p0 */
    SPUSH(IR_PARAM,  2, -1, -1, 1, 4, 0); /* n = p1 */
    SPUSH(IR_CONST,  9, -1, -1, 0, 4, 0);
    SPUSH(IR_COPY,   0,  9, -1, 0, 4, 0); /* i = 0 */
    SPUSH(IR_CONST,  3, -1, -1, 1, 4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LT,     5,  0,  2, 0, 4, 0);
    SPUSH(IR_CBR,   -1,  5,  3, 2, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 2, 0, 0);
    SPUSH(IR_STORE_PTR, -1, 8, 0, 0, 4, 0);
    fn->insts.data[fn->insts.len - 1].is_volatile = 1;
    SPUSH(IR_ADD,    7,  0,  3, 0, 4, 0);
    SPUSH(IR_COPY,   0,  7, -1, 0, 4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3, 0, 0);
    SPUSH(IR_RETURN,-1,  0, -1, 0, 0, 0);

    opt(&mod, 1, 0);

    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_STORE_PTR), 1);
    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 1);
    ir_module_free(&mod);
}

/* Negative 3: multi-exit loop (early break) must NOT be folded. */
static void test_opt_o1_scev_multi_exit(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 14);
    fn->name = xstrdup("scev_multi_exit");
    fn->next_label_id = 6;
    scev_init_meta(fn, 18, 4, 0);

    SPUSH(IR_PARAM,  9, -1, -1, 0,  4, 0); /* k = p0 */
    SPUSH(IR_CONST, 11, -1, -1, 0,  4, 0);
    SPUSH(IR_COPY,   0, 11, -1, 0,  4, 0);
    SPUSH(IR_COPY,   1, 11, -1, 0,  4, 0);
    SPUSH(IR_CONST,  2, -1, -1, 10, 4, 0);
    SPUSH(IR_CONST,  3, -1, -1, 1,  4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1,  0, 0);
    SPUSH(IR_LT,     5,  0,  2, 0,  4, 0);
    SPUSH(IR_CBR,   -1,  5,  4, 2,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 2,  0, 0);
    SPUSH(IR_EQ,    10,  0,  9, 0,  4, 0);
    SPUSH(IR_CBR,   -1, 10,  3, 4,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3,  0, 0);
    SPUSH(IR_ADD,    6,  1,  3, 0,  4, 0);
    SPUSH(IR_ADD,    7,  0,  3, 0,  4, 0);
    SPUSH(IR_COPY,   1,  6, -1, 0,  4, 0);
    SPUSH(IR_COPY,   0,  7, -1, 0,  4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1,  0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 4,  0, 0);
    SPUSH(IR_RETURN,-1,  1, -1, 0,  0, 0);

    opt(&mod, 1, 0);

    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 2);
    ir_module_free(&mod);
}

/* Negative 4: non-dominating exit_src (while (i != 1024 || j <= 0)). */
static void test_opt_o1_scev_nondom_exit(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 16);
    fn->name = xstrdup("scev_nondom_exit");
    fn->next_label_id = 6;
    scev_init_meta(fn, 18, 4, 0);

    SPUSH(IR_PARAM, 10, -1, -1, 0,    4, 0); /* init_i = p0 */
    SPUSH(IR_CONST, 11, -1, -1, 0,    4, 0);
    SPUSH(IR_COPY,   0, 10, -1, 0,    4, 0); /* i = init_i */
    SPUSH(IR_COPY,   1, 11, -1, 0,    4, 0); /* j = 0 */
    SPUSH(IR_CONST,  2, -1, -1, 1024, 4, 0);
    SPUSH(IR_CONST,  3, -1, -1, 0,    4, 0);
    SPUSH(IR_CONST,  4, -1, -1, 2,    4, 0);
    SPUSH(IR_CONST,  5, -1, -1, 1,    4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1,    0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1,    0, 0); /* header */
    SPUSH(IR_NE,     6,  0,  2, 0,    4, 0); /* i != 1024 */
    SPUSH(IR_CBR,   -1,  6,  2, 3,    0, 0); /* T->body(3), F->chk2(2) */
    SPUSH(IR_LABEL, -1, -1, -1, 2,    0, 0); /* chk2 (does NOT dom latch!) */
    SPUSH(IR_LE,     7,  1,  3, 0,    4, 0); /* j <= 0 */
    SPUSH(IR_CBR,   -1,  7,  4, 3,    0, 0); /* T->body(3), F->exit(4) */
    SPUSH(IR_LABEL, -1, -1, -1, 3,    0, 0); /* body/latch */
    SPUSH(IR_MUL,    8,  0,  4, 0,    4, 0); /* i *= 2 */
    SPUSH(IR_ADD,    9,  1,  5, 0,    4, 0); /* j += 1 */
    SPUSH(IR_COPY,   0,  8, -1, 0,    4, 0);
    SPUSH(IR_COPY,   1,  9, -1, 0,    4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1,    0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 4,    0, 0); /* exit */
    SPUSH(IR_RETURN,-1,  1, -1, 0,    0, 0);

    opt(&mod, 1, 0);

    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 1);
    ir_module_free(&mod);
}


/* Regression: opt_fold_arm_header_copies must NOT delete a loop-carried
 * backedge COPY (x = COPY (x >> 1)) in a self-loop block when x is only
 * used before the COPY in the same block and in the loop condition (not after
 * the loop), e.g. while ((x & 1ULL) == 0) { x >>= 1; c++; } return c;. */
static void test_opt_o1_preserve_loop_backedge_copy(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 16);
    fn->name = xstrdup("preserve_backedge_copy");
    fn->next_label_id = 5;
    scev_init_meta(fn, 18, 8, 1);

    SPUSH(IR_PARAM,  0, -1, -1, 0, 8, 1); /* p0 = x */
    SPUSH(IR_CONST,  1, -1, -1, 0, 4, 0); /* c_init = 0 */
    SPUSH(IR_COPY,   2,  0, -1, 0, 8, 1); /* x_phi = p0 */
    SPUSH(IR_COPY,   3,  1, -1, 0, 4, 0); /* c_phi = 0 */
    SPUSH(IR_CONST,  4, -1, -1, 1, 8, 1);
    SPUSH(IR_CONST,  5, -1, -1, 0, 8, 1);
    SPUSH(IR_CONST,  6, -1, -1, 1, 4, 0);
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 1, 0, 0); /* header */
    SPUSH(IR_BAND,   7,  2,  4, 0, 8, 1); /* x_phi & 1 */
    SPUSH(IR_EQ,     8,  7,  5, 0, 8, 1); /* (x_phi & 1) == 0 */
    SPUSH(IR_CBR,   -1,  8,  3, 2, 0, 0); /* T->body(2), F->exit(3) */
    SPUSH(IR_LABEL, -1, -1, -1, 2, 0, 0); /* body */
    SPUSH(IR_SHR,    9,  2,  4, 0, 8, 1); /* x_next = x_phi >> 1 */
    SPUSH(IR_ADD,   10,  3,  6, 0, 4, 0); /* c_next = c_phi + 1 */
    SPUSH(IR_COPY,   2,  9, -1, 0, 8, 1); /* x_phi = x_next */
    SPUSH(IR_COPY,   3, 10, -1, 0, 4, 0); /* c_phi = c_next */
    SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);
    SPUSH(IR_LABEL, -1, -1, -1, 3, 0, 0); /* exit */
    SPUSH(IR_RETURN,-1,  3, -1, 0, 4, 0); /* return c_phi (x_phi dead!) */

    opt(&mod, 1, 0);

    /* Find the IR_SHR in the rotated loop body and verify its input x_phi
     * still has a backedge IR_COPY from the IR_SHR result. */
    int found_shr = 0;
    int found_backedge_copy = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_SHR) {
            found_shr = 1;
            IRValue x_phi = in->a;
            IRValue x_next = in->dst;
            for (size_t j = 0; j < fn->insts.len; j++) {
                const IRInst *cp = &fn->insts.data[j];
                if (cp->op == IR_COPY && cp->dst == x_phi && cp->a == x_next) {
                    found_backedge_copy = 1;
                    break;
                }
            }
        }
    }
    T_ASSERT(found_shr);
    T_ASSERT(found_backedge_copy);
    ir_module_free(&mod);
}


/* ================================================================ */
/* Test: -O1 -ftree-ch copies compound `&&` multi-block header      */
/* ================================================================ */

static void test_opt_o1_tree_ch_compound_and(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 24);
    fn->name = xstrdup("ch_compound_and");
    fn->next_label_id = 10;
    scev_init_meta(fn, 24, 8, 0);

    /* long f(long *a, long n) {
     *   long i = 0, s = 0;
     *   while (i < n && a[i] != 0) { s += a[i]; i++; }
     *   return s;
     * } */
    SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1); /* a */
    SPUSH(IR_PARAM,    1, -1, -1, 1, 8, 0); /* n */
    SPUSH(IR_CONST,    2, -1, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3,  2, -1, 0, 8, 0); /* i = 0 */
    SPUSH(IR_COPY,     4,  2, -1, 0, 8, 0); /* s = 0 */
    SPUSH(IR_CONST,    5, -1, -1, 8, 8, 0); /* stride 8 */
    SPUSH(IR_CONST,    6, -1, -1, 1, 8, 0); /* step 1 */
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0); /* L1: i < n */
    SPUSH(IR_LT,       7,  3,  1, 0, 4, 0);
    SPUSH(IR_CBR,     -1,  7,  4, 2, 0, 0); /* T->L2, F->L4 */

    SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0); /* L2: a[i] != 0 */
    SPUSH(IR_MUL,      8,  3,  5, 0, 8, 0);
    SPUSH(IR_ADD,      9,  0,  8, 0, 8, 1);
    SPUSH(IR_LOAD_PTR,10,  9, -1, 0, 8, 0);
    SPUSH(IR_NE,      11, 10,  2, 0, 4, 0);
    SPUSH(IR_CBR,     -1, 11,  4, 3, 0, 0); /* T->L3, F->L4 */

    SPUSH(IR_LABEL,   -1, -1, -1, 3, 0, 0); /* L3: body */
    SPUSH(IR_ADD,     12,  4, 10, 0, 8, 0); /* s += a[i] (reuses header val 10!) */
    SPUSH(IR_ADD,     13,  3,  6, 0, 8, 0); /* i++ */
    SPUSH(IR_COPY,     4, 12, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3, 13, -1, 0, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 4, 0, 0); /* L4: exit */
    SPUSH(IR_RETURN,  -1,  4, -1, 0, 8, 0);

    opt(&mod, 1, 0);

    /* Both header exit tests (L1 and L2) must be duplicated into entry guard
     * + bottom test, giving >= 3 CBRs (2 entry guards + 2 bottom tests, or
     * folded i=0<n leaving >= 3 CBRs total) and >= 2 LOAD_PTRs. */
    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 3);
    T_ASSERT(count_op(&fn->insts, IR_LOAD_PTR) >= 2);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 -ftree-ch copies compound `||` multi-block header      */
/* ================================================================ */

static void test_opt_o1_tree_ch_compound_or(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 24);
    fn->name = xstrdup("ch_compound_or");
    fn->next_label_id = 10;
    scev_init_meta(fn, 24, 8, 0);

    /* long f(long *a) {
     *   long i = 0;
     *   while (a[i] == 1 || a[i] == 2) { a[i] = 3; i++; }
     *   return i;
     * } */
    SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1); /* a */
    SPUSH(IR_CONST,    1, -1, -1, 0, 8, 0);
    SPUSH(IR_COPY,     2,  1, -1, 0, 8, 0); /* i = 0 */
    SPUSH(IR_CONST,    3, -1, -1, 8, 8, 0);
    SPUSH(IR_CONST,    4, -1, -1, 1, 8, 0);
    SPUSH(IR_CONST,    5, -1, -1, 2, 8, 0);
    SPUSH(IR_CONST,    6, -1, -1, 3, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0); /* L1: a[i] == 1 */
    SPUSH(IR_MUL,      7,  2,  3, 0, 8, 0);
    SPUSH(IR_ADD,      8,  0,  7, 0, 8, 1);
    SPUSH(IR_LOAD_PTR, 9,  8, -1, 0, 8, 0);
    SPUSH(IR_EQ,      10,  9,  4, 0, 4, 0);
    SPUSH(IR_CBR,     -1, 10,  2, 3, 0, 0); /* T->L3(body), F->L2 */

    SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0); /* L2: a[i] == 2 */
    SPUSH(IR_EQ,      11,  9,  5, 0, 4, 0);
    SPUSH(IR_CBR,     -1, 11,  4, 3, 0, 0); /* T->L3(body), F->L4(exit) */

    SPUSH(IR_LABEL,   -1, -1, -1, 3, 0, 0); /* L3: body */
    SPUSH(IR_STORE_PTR,-1, 8,  6, 0, 8, 0); /* a[i] = 3 */
    SPUSH(IR_ADD,     12,  2,  4, 0, 8, 0);
    SPUSH(IR_COPY,     2, 12, -1, 0, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 4, 0, 0); /* L4: exit */
    SPUSH(IR_RETURN,  -1,  2, -1, 0, 8, 0);

    opt(&mod, 1, 0);

    /* Compound `||` header duplicated: >= 4 CBRs (2 entry + 2 bottom). */
    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 4);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 -ftree-ch handles multiple latches (continue)          */
/* ================================================================ */

static void test_opt_o1_tree_ch_multi_latch(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 24);
    fn->name = xstrdup("ch_multi_latch");
    fn->next_label_id = 10;
    scev_init_meta(fn, 24, 8, 0);

    /* long f(long *a, long n) {
     *   long i = 0, s = 0;
     *   while (i < n) {
     *     long v = a[i]; i++;
     *     if (v < 0) continue;
     *     s += v;
     *   }
     *   return s;
     * } */
    SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1); /* a */
    SPUSH(IR_PARAM,    1, -1, -1, 1, 8, 0); /* n */
    SPUSH(IR_CONST,    2, -1, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3,  2, -1, 0, 8, 0); /* i */
    SPUSH(IR_COPY,     4,  2, -1, 0, 8, 0); /* s */
    SPUSH(IR_CONST,    5, -1, -1, 8, 8, 0);
    SPUSH(IR_CONST,    6, -1, -1, 1, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0); /* L1: header */
    SPUSH(IR_LT,       7,  3,  1, 0, 4, 0);
    SPUSH(IR_CBR,     -1,  7,  5, 2, 0, 0); /* T->L2, F->L5 */

    SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0); /* L2: body */
    SPUSH(IR_MUL,      8,  3,  5, 0, 8, 0);
    SPUSH(IR_ADD,      9,  0,  8, 0, 8, 1);
    SPUSH(IR_LOAD_PTR,10,  9, -1, 0, 8, 0); /* v = a[i] */
    SPUSH(IR_ADD,     11,  3,  6, 0, 8, 0); /* i++ */
    SPUSH(IR_COPY,     3, 11, -1, 0, 8, 0);
    SPUSH(IR_LT,      12, 10,  2, 0, 4, 0); /* v < 0 */
    SPUSH(IR_CBR,     -1, 12,  3, 1, 0, 0); /* T->L1 (latch1!), F->L3 */

    SPUSH(IR_LABEL,   -1, -1, -1, 3, 0, 0); /* L3: store + s += v (latch2!) */
    SPUSH(IR_ADD,     13,  4, 10, 0, 8, 0);
    SPUSH(IR_STORE_PTR,-1, 9, 13, 0, 8, 0); /* prevent if-convert */
    SPUSH(IR_COPY,     4, 13, -1, 0, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 5, 0, 0); /* L5: exit */
    SPUSH(IR_RETURN,  -1,  4, -1, 0, 8, 0);

    opt(&mod, 1, 0);

    /* Header copied once even though latch1 is a CBR backedge. */
    T_ASSERT(count_op(&fn->insts, IR_CBR) >= 3);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 -ftree-ch enables LICM of param-pointer load           */
/* ================================================================ */

static void test_opt_o1_tree_ch_enables_licm_load(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 24);
    fn->name = xstrdup("ch_enables_licm_load");
    fn->next_label_id = 10;
    scev_init_meta(fn, 24, 8, 0);

    /* long f(long *p, long *out, long n) {
     *   long i = 0;
     *   while (i < n) { long v = *p; out[i] = v; i++; } // *p invariant if p != out?
     * }
     * Use pure read-only loop:
     * long f(const long *p, long n) {
     *   long i = 0, s = 0;
     *   while (i < n) { s = (s ^ *p) + i; i++; }
     *   return s;
     * } */
    SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1); /* p */
    SPUSH(IR_PARAM,    1, -1, -1, 1, 8, 0); /* n */
    SPUSH(IR_CONST,    2, -1, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3,  2, -1, 0, 8, 0); /* i = 0 */
    SPUSH(IR_COPY,     4,  2, -1, 0, 8, 0); /* s = 0 */
    SPUSH(IR_CONST,    5, -1, -1, 1, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0); /* L1: header */
    SPUSH(IR_LT,       6,  3,  1, 0, 4, 0);
    SPUSH(IR_CBR,     -1,  6,  3, 2, 0, 0); /* T->L2, F->L3 */

    SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0); /* L2: body */
    SPUSH(IR_LOAD_PTR, 7,  0, -1, 0, 8, 0); /* *p (param ptr load!) */
    SPUSH(IR_BXOR,     8,  4,  7, 0, 8, 0);
    SPUSH(IR_ADD,      9,  8,  3, 0, 8, 0);
    SPUSH(IR_ADD,     10,  3,  5, 0, 8, 0);
    SPUSH(IR_COPY,     4,  9, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3, 10, -1, 0, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 3, 0, 0); /* L3: exit */
    SPUSH(IR_RETURN,  -1,  4, -1, 0, 8, 0);

    opt(&mod, 1, 0);

    /* Confirm *p was hoisted BEFORE the loop header (first backedge target)
     * AND AFTER the entry guard CBR (so n <= 0 never dereferences p). */
    int guard_cbr_pos = -1, load_pos = -1, loop_hdr_pos = -1;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_CBR && guard_cbr_pos < 0)
            guard_cbr_pos = (int)i;
        if (fn->insts.data[i].op == IR_LOAD_PTR && load_pos < 0)
            load_pos = (int)i;
    }
    for (size_t i = 0; i < fn->insts.len; i++) {
        IRInst *in = &fn->insts.data[i];
        if (in->op == IR_BR || in->op == IR_CBR) {
            int targets[2] = { (int)in->imm, (in->op == IR_CBR) ? (int)in->b : -1 };
            for (int t = 0; t < 2; t++) {
                if (targets[t] < 0) continue;
                for (size_t j = 0; j < i; j++) {
                    if (fn->insts.data[j].op == IR_LABEL && fn->insts.data[j].imm == targets[t]) {
                        if (loop_hdr_pos < 0 || (int)j < loop_hdr_pos)
                            loop_hdr_pos = (int)j;
                    }
                }
            }
        }
    }
    T_ASSERT(guard_cbr_pos >= 0);
    T_ASSERT(load_pos > guard_cbr_pos);
    T_ASSERT(loop_hdr_pos > load_pos);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 -ftree-ch skips already do-while loop                  */
/* ================================================================ */

static void test_opt_o1_tree_ch_skip_dowhile(void) {
    IRModule mod;
    ir_module_init(&mod);
    IRFunction *fn = module_add_fn(&mod, 16);
    fn->name = xstrdup("ch_skip_dowhile");
    fn->next_label_id = 10;
    scev_init_meta(fn, 16, 8, 0);

    /* long f(long *a, long n) {
     *   long i = 0, s = 0;
     *   do { s ^= a[i]; i++; } while (i < n);
     *   return s;
     * } */
    SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1);
    SPUSH(IR_PARAM,    1, -1, -1, 1, 8, 0);
    SPUSH(IR_CONST,    2, -1, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3,  2, -1, 0, 8, 0);
    SPUSH(IR_COPY,     4,  2, -1, 0, 8, 0);
    SPUSH(IR_CONST,    5, -1, -1, 8, 8, 0);
    SPUSH(IR_CONST,    6, -1, -1, 1, 8, 0);
    SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

    SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0); /* L1: do-while body+latch */
    SPUSH(IR_MUL,      7,  3,  5, 0, 8, 0);
    SPUSH(IR_ADD,      8,  0,  7, 0, 8, 1);
    SPUSH(IR_LOAD_PTR, 9,  8, -1, 0, 8, 0);
    SPUSH(IR_BXOR,    10,  4,  9, 0, 8, 0);
    SPUSH(IR_ADD,     11,  3,  6, 0, 8, 0);
    SPUSH(IR_COPY,     4, 10, -1, 0, 8, 0);
    SPUSH(IR_COPY,     3, 11, -1, 0, 8, 0);
    SPUSH(IR_LT,      12,  3,  1, 0, 4, 0);
    SPUSH(IR_CBR,     -1, 12,  2, 1, 0, 0); /* T->L1, F->L2 */

    SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0);
    SPUSH(IR_RETURN,  -1,  4, -1, 0, 8, 0);

    opt(&mod, 1, 0);

    /* Must remain a single CBR (not duplicated). */
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_CBR), 1);
    ir_module_free(&mod);
}

/* ================================================================ */
/* Test: -O1 -ftree-ch respects cost budget and forbidden ops       */
/* ================================================================ */

static void test_opt_o1_tree_ch_skip_budget_and_forbidden(void) {
    /* Part 1: over-budget header (> 28 cost) must not be duplicated. */
    {
        IRModule mod;
        ir_module_init(&mod);
        IRFunction *fn = module_add_fn(&mod, 64);
        fn->name = xstrdup("ch_over_budget");
        fn->next_label_id = 10;
        scev_init_meta(fn, 64, 8, 0);

        SPUSH(IR_PARAM,  0, -1, -1, 0, 8, 1); /* p */
        SPUSH(IR_PARAM,  1, -1, -1, 1, 8, 0); /* n */
        SPUSH(IR_CONST,  2, -1, -1, 0, 8, 0);
        SPUSH(IR_COPY,   3,  2, -1, 0, 8, 0); /* i */
        SPUSH(IR_CONST,  4, -1, -1, 1, 8, 0);
        SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);

        SPUSH(IR_LABEL, -1, -1, -1, 1, 0, 0); /* L1: huge header */
        IRValue cur = 3;
        for (int k = 0; k < 20; k++) {
            /* 20 non-trivial loads (cost 40 > 28) */
            IRValue lv = 10 + k * 2;
            IRValue av = 11 + k * 2;
            SPUSH(IR_LOAD_PTR, lv, 0, -1, 0, 8, 0);
            fn->insts.data[fn->insts.len - 1].is_volatile = 0;
            SPUSH(IR_BXOR, av, cur, lv, 0, 8, 0);
            cur = av;
        }
        SPUSH(IR_LT,    55, cur,  1, 0, 4, 0);
        SPUSH(IR_CBR,   -1,  55,  3, 2, 0, 0);

        SPUSH(IR_LABEL, -1, -1, -1, 2, 0, 0); /* L2: body */
        SPUSH(IR_STORE_PTR, -1, 0, cur, 0, 8, 0);
        SPUSH(IR_ADD,   56,  3,  4, 0, 8, 0);
        SPUSH(IR_COPY,   3, 56, -1, 0, 8, 0);
        SPUSH(IR_BR,    -1, -1, -1, 1, 0, 0);

        SPUSH(IR_LABEL, -1, -1, -1, 3, 0, 0);
        SPUSH(IR_RETURN,-1,  3, -1, 0, 8, 0);

        opt(&mod, 1, 0);
        T_ASSERT_EQ_INT(count_op(&fn->insts, IR_CBR), 1);
        ir_module_free(&mod);
    }

    /* Part 2: header containing volatile load (side-effecting) must not be copied. */
    {
        IRModule mod;
        ir_module_init(&mod);
        IRFunction *fn = module_add_fn(&mod, 16);
        fn->name = xstrdup("ch_volatile_hdr");
        fn->next_label_id = 10;
        scev_init_meta(fn, 16, 8, 0);

        SPUSH(IR_PARAM,    0, -1, -1, 0, 8, 1); /* volatile long *p */
        SPUSH(IR_CONST,    1, -1, -1, 0, 8, 0);
        SPUSH(IR_COPY,     2,  1, -1, 0, 8, 0); /* c */
        SPUSH(IR_CONST,    3, -1, -1, 1, 8, 0);
        SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

        SPUSH(IR_LABEL,   -1, -1, -1, 1, 0, 0);
        SPUSH(IR_LOAD_PTR, 4,  0, -1, 0, 8, 0);
        fn->insts.data[fn->insts.len - 1].is_volatile = 1;
        SPUSH(IR_NE,       5,  4,  1, 0, 4, 0);
        SPUSH(IR_CBR,     -1,  5,  3, 2, 0, 0);

        SPUSH(IR_LABEL,   -1, -1, -1, 2, 0, 0);
        SPUSH(IR_ADD,      6,  2,  3, 0, 8, 0);
        SPUSH(IR_COPY,     2,  6, -1, 0, 8, 0);
        SPUSH(IR_BR,      -1, -1, -1, 1, 0, 0);

        SPUSH(IR_LABEL,   -1, -1, -1, 3, 0, 0);
        SPUSH(IR_RETURN,  -1,  2, -1, 0, 8, 0);

        opt(&mod, 1, 0);
        T_ASSERT_EQ_INT(count_op(&fn->insts, IR_LOAD_PTR), 1);
        T_ASSERT_EQ_INT(count_op(&fn->insts, IR_CBR), 1);
        ir_module_free(&mod);
    }
}


static int count_arm64_wb_insns(const EmitModule *em, int *n_pre, int *n_post) {
    int pre = 0, post = 0;
    for (size_t off = 0; off + 4 <= em->text.len; off += 4) {
        uint32_t w;
        memcpy(&w, em->text.data + off, 4);
        /* Single-reg pre/post-index load/store: [29:27]=111, [25:24]=00, bit21=0 */
        if ((w & 0x3B200000u) == 0x38000000u) {
            int mode = (int)((w >> 10) & 3u);
            if (mode == 3) pre++;
            else if (mode == 1) post++;
        }
    }
    if (n_pre) *n_pre = pre;
    if (n_post) *n_post = post;
    return pre + post;
}

static void compile_arm64_snippet(const char *src, int opt_level, int aid_mode,
                                  int *n_pre, int *n_post) {
    const TargetDesc *saved = target_current();
    target_set_current(target_arm64_macos());
    emit_set_object_mode(1);
    codegen_set_auto_inc_dec(aid_mode);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<auto_inc_dec>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);
    count_arm64_wb_insns(&em, n_pre, n_post);

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    codegen_set_auto_inc_dec(-1);
    emit_set_object_mode(0);
    target_set_current(saved);
}

static void test_opt_o1_auto_inc_dec_arm64(void) {
    const char *src =
        "package main;\n"
        "long sum_post(long *p, int n) {\n"
        "    long s = 0;\n"
        "    for (int i = 0; i < n; i++) s += *p++;\n"
        "    return s;\n"
        "}\n"
        "long sum_pre_inc(long *p, int n) {\n"
        "    long s = 0;\n"
        "    for (int i = 0; i < n; i++) s += *++p;\n"
        "    return s;\n"
        "}\n"
        "long sum_pre_dec(long *p, int n) {\n"
        "    long s = 0;\n"
        "    for (int i = 0; i < n; i++) s += *--p;\n"
        "    return s;\n"
        "}\n"
        "double sum_fp(double *p, int n) {\n"
        "    double s = 0.0;\n"
        "    for (int i = 0; i < n; i++) s += *p++;\n"
        "    return s;\n"
        "}\n";

    int pre = 0, post = 0;
    compile_arm64_snippet(src, 1, -1, &pre, &post);
    T_ASSERT(pre >= 2);   /* sum_pre_inc + sum_pre_dec */
    T_ASSERT(post >= 2);  /* sum_post + sum_fp */

    /* -fno-auto-inc-dec disables single-reg writeback emission */
    int pre_off = 0, post_off = 0;
    compile_arm64_snippet(src, 1, 0, &pre_off, &post_off);
    T_ASSERT_EQ_INT(pre_off, 0);
    T_ASSERT_EQ_INT(post_off, 0);

    /* -O0 keeps auto-inc-dec disabled by default */
    int pre_o0 = 0, post_o0 = 0;
    compile_arm64_snippet(src, 0, -1, &pre_o0, &post_o0);
    T_ASSERT_EQ_INT(pre_o0, 0);
    T_ASSERT_EQ_INT(post_o0, 0);
}


/* ================================================================ */
/* Test: -O1 opt_ivopts scaling accounts for step_dst uses          */
/* ================================================================ */

static void test_opt_o1_ivopts_scale_step_dst_use(void) {
    /* Case 1: both i and (i+1) are multiplied by 3 (CSE'd with latch step).
     * Scaling i by 3 must also rewrite MUL(step_dst, 3) -> COPY step_dst,
     * leaving zero IR_MUL instructions in the loop (not a double-scaled 9*(i+1)). */
    const char *src_mul =
        "package main;\n"
        "unsigned f_mul(void) {\n"
        "    unsigned i, acc = 0;\n"
        "    for (i = 0; i < 1000u; i++)\n"
        "        acc += (i * 3u + 7u) ^ ((i + 1u) * 3u + 7u);\n"
        "    return acc;\n"
        "}\n";
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src_mul, "<ivopts_step_mul>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];
    T_ASSERT_EQ_INT(count_op(&fn->insts, IR_MUL), 0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);

    /* Case 2: i is multiplied by 3, while (i+1) is used unscaled in XOR.
     * Scaling i by 3 would silently scale step_dst=(i+1) and corrupt XOR,
     * so opt_ivopts must refuse scaling (bound stays 1000, not 3000). */
    const char *src_bare =
        "package main;\n"
        "unsigned f_bare(void) {\n"
        "    unsigned i, acc = 0;\n"
        "    for (i = 0; i < 1000u; i++)\n"
        "        acc += (i * 3u) ^ (i + 1u);\n"
        "    return acc;\n"
        "}\n";
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src_bare, "<ivopts_step_bare>", &tokens), FAKECC_OK);
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);
    T_ASSERT(ir.functions.len >= 1);
    fn = &ir.functions.data[0];
    int saw_scaled_bound = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == IR_CONST && fn->insts.data[i].imm == 3000)
            saw_scaled_bound = 1;
    }
    T_ASSERT_EQ_INT(saw_scaled_bound, 0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
}

/* ================================================================ */
/* Test: -O1 opt_iv_to_pointer respects hoisted GADDR def order     */
/* ================================================================ */

static void test_opt_o1_iv_to_pointer_hoisted_gaddr(void) {
    /* Global array base hoisted to the end of preheader (after piv_init_i)
     * must be defined before any pointer-IV init COPY/ADD reads it. */
    const char *src =
        "package main;\n"
        "static const char *tbl[8] = { \"a\", \"bb\", \"ccc\", \"d\", \"ee\", \"f\", \"gg\", \"h\" };\n"
        "int sum_lens(void) {\n"
        "    int total = 0;\n"
        "    for (int i = 0; i < 8; i++) {\n"
        "        const char *s = tbl[i];\n"
        "        int n = 0;\n"
        "        while (s[n]) n++;\n"
        "        total += n + (int)tbl[i][0];\n"
        "    }\n"
        "    return total;\n"
        "}\n";
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<iv_ptr_gaddr_order>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];

    /* For every IR_GADDR defining value v, no instruction before it in the
     * entry/preheader straight-line prefix may read v. */
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *g = &fn->insts.data[i];
        if (g->op != IR_GADDR || g->dst < 0) continue;
        IRValue gv = g->dst;
        for (size_t j = 0; j < i; j++) {
            const IRInst *u = &fn->insts.data[j];
            if (u->op == IR_LABEL) break; /* stay within entry block */
            int reads_gv = (u->op != IR_ADDR && u->a == gv)
                || (u->op != IR_CBR && u->op != IR_CALL && u->op != IR_ASM && u->b == gv);
            T_ASSERT_EQ_INT(reads_gv, 0);
        }
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
}

/* ================================================================ */
/* Test: -O1 -fprintf-return-value (C99 sprintf/snprintf folding)   */
/* ================================================================ */

static void inspect_printf_fn(const char *src, int opt_level, int prv_mode,
                              int *out_calls, int *out_const_ret,
                              int64_t *out_ret_val) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    opt_set_printf_return_value(prv_mode);
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<printf_rv>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];

    int calls = 0;
    int nret = 0;
    int const_ret = 0;
    int64_t ret_val = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op == IR_CALL && in->call_name
            && (strcmp(in->call_name, "sprintf") == 0
                || strcmp(in->call_name, "snprintf") == 0
                || strcmp(in->call_name, "__builtin_sprintf") == 0
                || strcmp(in->call_name, "__builtin_snprintf") == 0)) {
            calls++;
        }
        if (in->op == IR_RETURN && in->a >= 0) {
            nret++;
            IRValue rv = in->a;
            for (int hop = 0; hop < 4; hop++) {
                const IRInst *def = NULL;
                int cnt = 0;
                for (size_t j = 0; j < fn->insts.len; j++) {
                    if (fn->insts.data[j].dst == rv) {
                        def = &fn->insts.data[j];
                        cnt++;
                    }
                }
                if (cnt != 1 || !def) break;
                if (def->op == IR_COPY && def->a >= 0) { rv = def->a; continue; }
                if (def->op == IR_CONST && !def->is_float) {
                    const_ret = 1;
                    ret_val = def->imm;
                }
                break;
            }
        }
    }
    if (nret != 1) const_ret = 0;
    *out_calls = calls;
    *out_const_ret = const_ret;
    *out_ret_val = ret_val;

    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_printf_return_value(-1);
    target_set_current(saved_tgt);
}

static void test_opt_o1_printf_return_value_exact(void) {
    struct {
        const char *src;
        int expect_calls;
        int64_t expect_ret;
    } cases[] = {
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) { return sprintf(b, \"hello world\"); }\n",
            1, 11
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) { return sprintf(b, \"100%%\"); }\n",
            1, 4
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b, int c) { return sprintf(b, \"%5c:%-3c\", c, c); }\n",
            1, 9
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b, const char *s) {\n"
            "    return sprintf(b, \"%s|%5s|%.2s|%6.2s|%4.0s\", \"abc\", \"ab\", \"abcde\", \"abcde\", s);\n"
            "}\n",
            1, 3 + 1 + 5 + 1 + 2 + 1 + 6 + 1 + 4
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) {\n"
            "    return sprintf(b, \"%d|%i|%+d|% d|%05d|%.0d|%.5d\", 0, -42, 42, 42, 42, 0, -7);\n"
            "}\n",
            1, 1 + 1 + 3 + 1 + 3 + 1 + 3 + 1 + 5 + 1 + 0 + 1 + 6
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) {\n"
            "    return sprintf(b, \"%hhd|%hd|%ld|%lld\", 256, -1, 10000000000L, -9223372036854775807LL - 1LL);\n"
            "}\n",
            1, 1 + 1 + 2 + 1 + 11 + 1 + 20
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) {\n"
            "    return sprintf(b, \"%u|%.0u|%#x|%#x|%#X|%.0x|%hhx\", 0u, 0u, 0u, 255u, 16u, 0u, 0x1234u);\n"
            "}\n",
            1, 1 + 1 + 0 + 1 + 1 + 1 + 4 + 1 + 4 + 1 + 0 + 1 + 2
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) {\n"
            "    return sprintf(b, \"%#o|%#.0o|%#o|%#.2o|%#.3o|%llu\", 0u, 0u, 7u, 7u, 7u, 18446744073709551615ULL);\n"
            "}\n",
            1, 1 + 1 + 1 + 1 + 2 + 1 + 2 + 1 + 3 + 1 + 20
        },
        {
            "package main;\n"
            "int sprintf(char *dst, const char *fmt, ...);\n"
            "int f(char *b) {\n"
            "    return sprintf(b, \"%*d|%*d|%.*d|%.*d|%.*s|%.*s\", 6, 42, -6, 42, 5, 7, -3, 0, 2, \"hello\", -1, \"hello\");\n"
            "}\n",
            1, 6 + 1 + 6 + 1 + 5 + 1 + 1 + 1 + 2 + 1 + 5
        }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int calls = -1, const_ret = 0;
        int64_t ret_val = -1;
        inspect_printf_fn(cases[i].src, 1, -1, &calls, &const_ret, &ret_val);
        T_ASSERT_EQ_INT(calls, cases[i].expect_calls);
        T_ASSERT_EQ_INT(const_ret, 1);
        T_ASSERT_EQ_INT((int)ret_val, (int)cases[i].expect_ret);
    }
}

static void test_opt_o1_printf_return_value_snprintf_zero_and_trunc(void) {
    /* snprintf(0, 0, ...) is a pure length query: eliminate the call completely. */
    const char *src_zero =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(void) { return snprintf((char *)0, 0ul, \"x=%d, s=%s\", 123, \"ab\"); }\n";
    int calls = -1, const_ret = 0;
    int64_t ret_val = -1;
    inspect_printf_fn(src_zero, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 0);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 11);

    /* Truncating snprintf(buf, 4, "hello %d", 12345): return value is full 11,
     * and the call is preserved so buf still receives "hel\0". */
    const char *src_trunc =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *buf) { return snprintf(buf, 4ul, \"hello %d\", 12345); }\n";
    inspect_printf_fn(src_trunc, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 11);
}

static void test_opt_o1_printf_return_value_range(void) {
    const char *src_ge1 =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *b, int x) { return snprintf(b, 32ul, \"%d\", x) >= 1; }\n";
    int calls = -1, const_ret = 0;
    int64_t ret_val = -1;
    inspect_printf_fn(src_ge1, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 1);

    const char *src_lt0 =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *b, int x) { return snprintf(b, 32ul, \"%d\", x) < 0; }\n";
    inspect_printf_fn(src_lt0, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 0);

    const char *src_le11 =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *b, int x) { return snprintf(b, 32ul, \"%d\", x) <= 11; }\n";
    inspect_printf_fn(src_le11, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 1);

    /* Non-tautological comparison (<= 5) must NOT fold. */
    const char *src_le5 =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *b, int x) { return snprintf(b, 32ul, \"%d\", x) <= 5; }\n";
    inspect_printf_fn(src_le5, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 0);

    /* %hhx range [1, 2] and %.4s range [0, 4]. */
    const char *src_hhx =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(char *b, unsigned u, const char *s) {\n"
        "    return snprintf(b, 32ul, \"%hhx:%.4s\", u, s) <= 7;\n"
        "}\n";
    inspect_printf_fn(src_hhx, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 1);

    /* Pure query snprintf(0, 0, "%d", x) >= 1 folds to 1 and drops dead call. */
    const char *src_zero_range =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(int x) { return snprintf((char *)0, 0ul, \"%d\", x) >= 1; }\n";
    inspect_printf_fn(src_zero_range, 1, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 0);
    T_ASSERT_EQ_INT(const_ret, 1);
    T_ASSERT_EQ_INT((int)ret_val, 1);
}

static void test_opt_o1_printf_return_value_conservative_and_flags(void) {
    const char *bailouts[] = {
        "package main;\n"
        "int sprintf(char *dst, const char *fmt, ...);\n"
        "int f(char *b, int *np) { return sprintf(b, \"hi%n\", np); }\n",

        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(void *p) { return snprintf((char *)0, 0ul, \"%p\", p); }\n",

        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(void) { return snprintf((char *)0, 0ul, \"%f\", 1.5); }\n",

        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(const char *fmt) { return snprintf((char *)0, 0ul, fmt, 1); }\n",

        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(int w) { return snprintf((char *)0, 0ul, \"%*d\", w, 1); }\n",
    };
    for (size_t i = 0; i < sizeof(bailouts) / sizeof(bailouts[0]); i++) {
        int calls = -1, const_ret = 0;
        int64_t ret_val = -1;
        inspect_printf_fn(bailouts[i], 1, -1, &calls, &const_ret, &ret_val);
        T_ASSERT_EQ_INT(calls, 1);
        T_ASSERT_EQ_INT(const_ret, 0);
    }

    const char *src_simple =
        "package main;\n"
        "int snprintf(char *dst, unsigned long n, const char *fmt, ...);\n"
        "int f(void) { return snprintf((char *)0, 0ul, \"hello\"); }\n";
    int calls = -1, const_ret = 0;
    int64_t ret_val = -1;
    /* -fno-fprintf-return-value disables folding even at -O1. */
    inspect_printf_fn(src_simple, 1, 0, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 0);

    /* -O0 keeps folding disabled by default. */
    inspect_printf_fn(src_simple, 0, -1, &calls, &const_ret, &ret_val);
    T_ASSERT_EQ_INT(calls, 1);
    T_ASSERT_EQ_INT(const_ret, 0);
}

/* ================================================================ */
/* -fstdarg-opt (GCC tree-stdarg.cc) unit tests                     */
/* ================================================================ */

static int text_has_xmm_va_save(const uint8_t *buf, size_t len) {
    /* Prologue XMM save sequence starts with: test %al, %al (84 C0),
     * followed by je rel32 (0F 84 xx xx xx xx), followed by movaps (0F 29). */
    for (size_t i = 0; i + 8 <= len; i++) {
        if (buf[i] == 0x84 && buf[i + 1] == 0xC0
            && buf[i + 2] == 0x0F && buf[i + 3] == 0x84) {
            size_t p = i + 8;
            if (p < len && (buf[p] & 0xF0) == 0x40) p++;
            if (p + 2 <= len && buf[p] == 0x0F && buf[p + 1] == 0x29)
                return 1;
        }
    }
    return 0;
}

static void inspect_stdarg_fn(const char *src, int opt_level, int stdarg_mode,
                              int *out_done, int *out_gpr, int *out_fpr,
                              int *out_need_area, int *out_has_xmm_save) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    opt_set_stdarg_opt(stdarg_mode);
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<stdarg_opt>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];

    if (out_done) *out_done = fn->va_opt_done;
    if (out_gpr) *out_gpr = fn->va_gpr_needed;
    if (out_fpr) *out_fpr = fn->va_fpr_needed;
    if (out_need_area) *out_need_area = fn->va_needs_save_area;

    if (out_has_xmm_save) {
        EmitModule em;
        emit_module_init(&em);
        codegen_set_o1_mode(opt_level >= 1);
        codegen(&ir, &em, 0);
        *out_has_xmm_save = text_has_xmm_va_save((const uint8_t *)em.text.data, em.text.len);
        emit_module_free(&em);
    }

    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_stdarg_opt(-1);
    target_set_current(saved_tgt);
}

static void test_opt_o1_stdarg_no_va_start(void) {
    int done = 0, gpr = -1, fpr = -1, area = -1, xmm = -1;
    const char *src_none =
        "package main;\n"
        "int f(int a, ...) { return a + 1; }\n";
    inspect_stdarg_fn(src_none, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 0);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 0);
    T_ASSERT_EQ_INT(xmm, 0);

    /* Dead va_start eliminated by DCE/CCP should also yield 0/0. */
    const char *src_dead =
        "package main;\n"
        "int f(int a, ...) {\n"
        "  if (0) {\n"
        "    va_list ap;\n"
        "    va_start(ap, a);\n"
        "    int x = va_arg(ap, int);\n"
        "    va_end(ap);\n"
        "    return x;\n"
        "  }\n"
        "  return a;\n"
        "}\n";
    inspect_stdarg_fn(src_dead, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 0);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 0);
    T_ASSERT_EQ_INT(xmm, 0);
}

static void test_opt_o1_stdarg_gp_and_fp_bounds(void) {
    int done = 0, gpr = -1, fpr = -1, area = -1, xmm = -1;

    /* Finite GP-only (2 va_args) outside loop -> gpr=2, fpr=0, no XMM save. */
    const char *src_gp2 =
        "package main;\n"
        "long f(int n, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, n);\n"
        "  int a = va_arg(ap, int);\n"
        "  long b = va_arg(ap, long);\n"
        "  va_end(ap);\n"
        "  return (long)a + b;\n"
        "}\n";
    inspect_stdarg_fn(src_gp2, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 2);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 0);

    /* Mutually exclusive branches -> longest path = 1 GP, 0 FP. */
    const char *src_branch =
        "package main;\n"
        "long f(int c, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, c);\n"
        "  long r;\n"
        "  if (c) r = (long)va_arg(ap, int);\n"
        "  else r = va_arg(ap, long);\n"
        "  va_end(ap);\n"
        "  return r;\n"
        "}\n";
    inspect_stdarg_fn(src_branch, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 1);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 0);

    /* GP-only in loop -> gpr=6, fpr=0, no XMM save. */
    const char *src_gp_loop =
        "package main;\n"
        "int f(int n, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, n);\n"
        "  int s = 0;\n"
        "  for (int i = 0; i < n; i++) s += va_arg(ap, int);\n"
        "  va_end(ap);\n"
        "  return s;\n"
        "}\n";
    inspect_stdarg_fn(src_gp_loop, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 6);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 0);

    /* FP-only (2 doubles) -> gpr=0, fpr=2, XMM save emitted. */
    const char *src_fp2 =
        "package main;\n"
        "double f(int n, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, n);\n"
        "  double a = va_arg(ap, double);\n"
        "  double b = va_arg(ap, double);\n"
        "  va_end(ap);\n"
        "  return a + b;\n"
        "}\n";
    inspect_stdarg_fn(src_fp2, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 0);
    T_ASSERT_EQ_INT(fpr, 2);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 1);

    /* Mixed aggregate { double; long } -> gpr=1, fpr=1. */
    const char *src_mixed =
        "package main;\n"
        "struct Pair { double d; long l; };\n"
        "long f(int n, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, n);\n"
        "  struct Pair p = va_arg(ap, struct Pair);\n"
        "  va_end(ap);\n"
        "  return p.l + (long)p.d;\n"
        "}\n";
    inspect_stdarg_fn(src_mixed, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 1);
    T_ASSERT_EQ_INT(fpr, 1);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 1);

    /* MEMORY-class aggregate (>16B) -> overflow stack only: gpr=0, fpr=0, area=0. */
    const char *src_big =
        "package main;\n"
        "struct Big { long a[4]; };\n"
        "long f(int n, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, n);\n"
        "  struct Big b = va_arg(ap, struct Big);\n"
        "  va_end(ap);\n"
        "  return b.a[0] + b.a[3];\n"
        "}\n";
    inspect_stdarg_fn(src_big, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 0);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 0);
    T_ASSERT_EQ_INT(xmm, 0);
}

static void test_opt_o1_stdarg_escape_va_copy_and_flags(void) {
    int done = 0, gpr = -1, fpr = -1, area = -1, xmm = -1;

    /* Non-escaping va_copy + GP va_arg -> gpr=1, fpr=0, no XMM save. */
    const char *src_copy_ok =
        "package main;\n"
        "int f(int n, ...) {\n"
        "  va_list ap, ap2;\n"
        "  va_start(ap, n);\n"
        "  va_copy(ap2, ap);\n"
        "  int x = va_arg(ap2, int);\n"
        "  va_end(ap2);\n"
        "  va_end(ap);\n"
        "  return x;\n"
        "}\n";
    inspect_stdarg_fn(src_copy_ok, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 1);
    T_ASSERT_EQ_INT(fpr, 0);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 0);

    /* Direct escape to external function -> conservative full save (6/8). */
    const char *src_escape =
        "package main;\n"
        "int vhelper(const char *fmt, va_list ap);\n"
        "int f(const char *fmt, ...) {\n"
        "  va_list ap;\n"
        "  va_start(ap, fmt);\n"
        "  int r = vhelper(fmt, ap);\n"
        "  va_end(ap);\n"
        "  return r;\n"
        "}\n";
    inspect_stdarg_fn(src_escape, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 6);
    T_ASSERT_EQ_INT(fpr, 8);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 1);

    /* Escape through va_copy -> conservative full save (6/8). */
    const char *src_copy_escape =
        "package main;\n"
        "int vhelper(const char *fmt, va_list ap);\n"
        "int f(const char *fmt, ...) {\n"
        "  va_list ap, ap2;\n"
        "  va_start(ap, fmt);\n"
        "  va_copy(ap2, ap);\n"
        "  int r = vhelper(fmt, ap2);\n"
        "  va_end(ap2);\n"
        "  va_end(ap);\n"
        "  return r;\n"
        "}\n";
    inspect_stdarg_fn(src_copy_escape, 1, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 1);
    T_ASSERT_EQ_INT(gpr, 6);
    T_ASSERT_EQ_INT(fpr, 8);
    T_ASSERT_EQ_INT(area, 1);
    T_ASSERT_EQ_INT(xmm, 1);

    /* -fno-stdarg-opt disables the pass at -O1 -> unanalyzed, full save. */
    const char *src_simple =
        "package main;\n"
        "int f(int a, ...) { return a; }\n";
    inspect_stdarg_fn(src_simple, 1, 0, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 0);
    T_ASSERT_EQ_INT(gpr, -1);
    T_ASSERT_EQ_INT(fpr, -1);
    T_ASSERT_EQ_INT(xmm, 1);

    /* -O0 keeps -fstdarg-opt disabled by default -> unanalyzed, full save. */
    inspect_stdarg_fn(src_simple, 0, -1, &done, &gpr, &fpr, &area, &xmm);
    T_ASSERT_EQ_INT(done, 0);
    T_ASSERT_EQ_INT(gpr, -1);
    T_ASSERT_EQ_INT(fpr, -1);
    T_ASSERT_EQ_INT(xmm, 1);
}

/* ---- -fbranch-count-reg (GCC loop-doloop.cc) tests ---- */

/* Check whether x86-64 machine code contains sub $1, %r followed directly by
 * short jne (0x75) with no intervening cmp/test:
 *   83 e8..ef 01 75     (32-bit sub $1, r32; jne)
 *   41 83 e8..ef 01 75  (32-bit sub $1, r8d..r15d; jne)
 *   48/49 83 e8..ef 01 75 (64-bit sub $1, r64; jne) */
static int text_has_x64_sub1_jne(const uint8_t *buf, size_t len) {
    for (size_t i = 0; i + 4 <= len; i++) {
        if (buf[i] == 0x83 && buf[i + 1] >= 0xE8 && buf[i + 1] <= 0xEF
            && buf[i + 2] == 0x01 && buf[i + 3] == 0x75)
            return 1;
    }
    return 0;
}

static void inspect_bcr_fn(const char *src, int opt_level, int bcr_override,
                           int *out_has_countdown, int *out_sub_width,
                           int *out_has_x64_sub_jne) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    opt_set_branch_count_reg(bcr_override);
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<bcr>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];

    int has_cd = 0, sw = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        const IRInst *in = &fn->insts.data[i];
        if (in->op != IR_SUB || in->is_float || in->b < 0) continue;
        int b_is_one = 0;
        for (size_t j = 0; j < fn->insts.len; j++) {
            if (fn->insts.data[j].op == IR_CONST && fn->insts.data[j].dst == in->b
                && !fn->insts.data[j].is_float && fn->insts.data[j].imm == 1) {
                b_is_one = 1;
                break;
            }
        }
        if (!b_is_one) continue;
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            const IRInst *c = &fn->insts.data[j];
            if (c->op != IR_NE || c->is_float) continue;
            if (c->a != in->dst && c->b != in->dst) continue;
            IRValue zv = (c->a == in->dst) ? c->b : c->a;
            int z_is_zero = 0;
            for (size_t k = 0; k < fn->insts.len; k++) {
                if (fn->insts.data[k].op == IR_CONST && fn->insts.data[k].dst == zv
                    && !fn->insts.data[k].is_float && fn->insts.data[k].imm == 0) {
                    z_is_zero = 1;
                    break;
                }
            }
            if (z_is_zero) {
                has_cd = 1;
                sw = in->width;
                break;
            }
        }
        if (has_cd) break;
    }
    if (out_has_countdown) *out_has_countdown = has_cd;
    if (out_sub_width) *out_sub_width = sw;

    if (out_has_x64_sub_jne) {
        EmitModule em;
        emit_module_init(&em);
        codegen_set_o1_mode(opt_level >= 1);
        codegen(&ir, &em, 0);
        *out_has_x64_sub_jne = text_has_x64_sub1_jne((const uint8_t *)em.text.data, em.text.len);
        emit_module_free(&em);
    }

    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_branch_count_reg(-1);
    target_set_current(saved_tgt);
}

static void test_opt_o1_branch_count_reg_basic(void) {
    int cd = 0, sw = 0, x64 = 0;

    /* 1. Variable bound: for (int i = 0; i < n; i++) */
    const char *src_var =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = 0; i < n; i++) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_var, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);

    /* 2. Constant bound: for (int i = 0; i < 100; i++) */
    const char *src_const =
        "package main;\n"
        "int f(int x) {\n"
        "  for (int i = 0; i < 100; i++) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_const, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);

    /* 3. Non-zero init, <=, step > 1: for (int i = 3; i <= 20; i += 2) */
    const char *src_le_step =
        "package main;\n"
        "int f(int x) {\n"
        "  for (int i = 3; i <= 20; i += 2) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_le_step, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);

    /* 4. != bound with variable n: for (int i = 0; i != n; i++) */
    const char *src_ne =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = 0; i != n; i++) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_ne, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);

    /* 5. Non-power-of-2 step with variable bound: for (int i = 0; i < n; i += 3) */
    const char *src_step3 =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = 0; i < n; i += 3) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_step3, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);
}

static void test_opt_o1_branch_count_reg_64bit_and_down(void) {
    int cd = 0, sw = 0, x64 = 0;

    /* 1. 64-bit unsigned upward loop. */
    const char *src_u64 =
        "package main;\n"
        "unsigned long f(unsigned long n, unsigned long x) {\n"
        "  for (unsigned long i = 0; i < n; i++) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_u64, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 8);
    T_ASSERT_EQ_INT(x64, 1);

    /* 2. 64-bit signed with non-zero init and step=4. */
    const char *src_i64 =
        "package main;\n"
        "long f(long n, long x) {\n"
        "  for (long i = 5; i < n; i += 4) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_i64, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 8);
    T_ASSERT_EQ_INT(x64, 1);

    /* 3. Downward loop with bound != 0: for (int i = n; i > 2; i--) */
    const char *src_down =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = n; i > 2; i--) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_down, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);

    /* 4. Downward >= with step=2: for (int i = n; i >= 1; i -= 2) */
    const char *src_down_ge =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = n; i >= 1; i -= 2) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_down_ge, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 1);
    T_ASSERT_EQ_INT(sw, 4);
    T_ASSERT_EQ_INT(x64, 1);
}

static void test_opt_o1_branch_count_reg_safety_and_flags(void) {
    int cd = 0, sw = 0, x64 = 0;

    /* 1. IV used in body -> must NOT rewrite to countdown. */
    const char *src_iv_used =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = 0; i < n; i++) x = (x ^ i) * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_iv_used, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 0);

    /* 2. Unguarded do-while -> must NOT rewrite (n <= 0 still runs 1 iter). */
    const char *src_dowhile =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  int i = 0;\n"
        "  do { x = x * 3 + 1; i++; } while (i < n);\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_dowhile, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 0);

    /* 3. INT_MAX inclusive bound (<= 2147483647) -> must NOT rewrite. */
    const char *src_intmax =
        "package main;\n"
        "int f(int x) {\n"
        "  for (int i = 0; i <= 2147483647; i++) {\n"
        "    x = x * 3 + 1;\n"
        "    if (x == 0) break;\n"
        "  }\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_intmax, 1, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 0);

    /* 4. -fno-branch-count-reg disables rewrite at -O1. */
    const char *src_var =
        "package main;\n"
        "int f(int n, int x) {\n"
        "  for (int i = 0; i < n; i++) x = x * 3 + 1;\n"
        "  return x;\n"
        "}\n";
    inspect_bcr_fn(src_var, 1, 0, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 0);
    T_ASSERT_EQ_INT(x64, 0);

    /* 5. -O0 does NOT trigger -fbranch-count-reg. */
    inspect_bcr_fn(src_var, 0, -1, &cd, &sw, &x64);
    T_ASSERT_EQ_INT(cd, 0);
    T_ASSERT_EQ_INT(x64, 0);
}


/* ======================================================================== */
/* -fbit-tests (GCC tree-switch-conversion.cc bit_test_cluster)             */
/* ======================================================================== */

static void inspect_bit_tests_fn(const char *src, int opt_level, int bt_override,
                                 int *out_shl, int *out_shr, int *out_band,
                                 int *out_eq, int *out_br_table) {
    opt_set_bit_tests(bt_override);
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<bt>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    T_ASSERT(ir.functions.len >= 1);
    IRFunction *fn = &ir.functions.data[0];

    if (out_shl) *out_shl = count_op(&fn->insts, IR_SHL);
    if (out_shr) *out_shr = count_op(&fn->insts, IR_SHR);
    if (out_band) *out_band = count_op(&fn->insts, IR_BAND);
    if (out_eq) *out_eq = count_op(&fn->insts, IR_EQ);
    if (out_br_table) *out_br_table = count_op(&fn->insts, IR_BR_TABLE);

    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_bit_tests(-1);
}

static void test_opt_o1_bit_tests_single_target(void) {
    int n_shl = 0, n_shr = 0, n_band = 0, n_eq = 0, n_jt = 0;

    /* 1. Vowel switch (span 20 < 32, 5 cases -> 1 target). */
    const char *src_vowels =
        "package main;\n"
        "int is_vowel(int c) {\n"
        "  switch (c) {\n"
        "  case 'a': case 'e': case 'i': case 'o': case 'u':\n"
        "    return 1;\n"
        "  default:\n"
        "    return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_vowels, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shr >= 1 || n_shl >= 1);
    T_ASSERT(n_band >= 1);
    T_ASSERT_EQ_INT(n_eq, 0);
    T_ASSERT_EQ_INT(n_jt, 0);

    /* 2. 64-bit span single target (1..60, span 59 <= 63). */
    const char *src_span59 =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 1: case 5: case 17: case 42: case 60:\n"
        "    return 7;\n"
        "  default:\n"
        "    return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_span59, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shr >= 1 || n_shl >= 1);
    T_ASSERT(n_band >= 1);
    T_ASSERT_EQ_INT(n_eq, 0);

    /* 3. Negative cases and INT_MIN boundary (overflow-safe unsigned diff). */
    const char *src_neg =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case -30: case -10: case 0: case 15: case 25:\n"
        "    return 3;\n"
        "  default:\n"
        "    return -1;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_neg, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shr >= 1 || n_shl >= 1);
    T_ASSERT(n_band >= 1);
    T_ASSERT_EQ_INT(n_eq, 0);

    const char *src_intmin =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case -2147483647 - 1: case -2147483645: case -2147483638: case -2147483628:\n"
        "    return 9;\n"
        "  default:\n"
        "    return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_intmin, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shr >= 1 || n_shl >= 1);
    T_ASSERT(n_band >= 1);
    T_ASSERT_EQ_INT(n_eq, 0);
}

static void test_opt_o1_bit_tests_multi_target_and_flags(void) {
    int n_shl = 0, n_shr = 0, n_band = 0, n_eq = 0, n_jt = 0;

    /* 1. Two targets, 5 cases, span <= 63 -> 1 shift + 2 bitmask BANDs. */
    const char *src_2tgt =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 1: case 5: case 20: return 11;\n"
        "  case 2: case 50: return 22;\n"
        "  default: return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_2tgt, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shl >= 1);
    T_ASSERT(n_band >= 2);
    T_ASSERT_EQ_INT(n_eq, 0);

    /* 2. Three targets, 6 cases, span <= 63 -> 1 shift + 3 bitmask BANDs. */
    const char *src_3tgt =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 0: case 10: return 1;\n"
        "  case 20: case 30: return 2;\n"
        "  case 40: case 60: return 3;\n"
        "  default: return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_3tgt, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shl >= 1);
    T_ASSERT(n_band >= 3);
    T_ASSERT_EQ_INT(n_eq, 0);

    /* 3a. Pairwise span >= 64 (no cluster fits in 64 bits) -> NO bit-test. */
    const char *src_wide =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 0: case 64: case 128: case 192: return 1;\n"
        "  default: return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_wide, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT_EQ_INT(n_shl, 0);
    T_ASSERT_EQ_INT(n_shr, 0);
    T_ASSERT_EQ_INT(n_band, 0);

    /* 3b. Mixed switch: sub-cluster [0, 20, 40] uses bit-test + outlier [64] uses simple. */
    const char *src_sub =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 0: case 20: case 40: case 64: return 1;\n"
        "  default: return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_sub, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT(n_shr >= 1 || n_shl >= 1);
    T_ASSERT(n_band >= 1);
    T_ASSERT_EQ_INT(n_eq, 1);

    /* 4. Contiguous single-target range -> unsigned range check, NOT bit-test. */
    const char *src_contig =
        "package main;\n"
        "int f(int x) {\n"
        "  switch (x) {\n"
        "  case 10: case 11: case 12: case 13: case 14: return 1;\n"
        "  default: return 0;\n"
        "  }\n"
        "}\n";
    inspect_bit_tests_fn(src_contig, 1, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT_EQ_INT(n_shl, 0);
    T_ASSERT_EQ_INT(n_shr, 0);
    T_ASSERT_EQ_INT(n_band, 0);
    T_ASSERT_EQ_INT(n_eq, 0);

    /* 5. -fno-bit-tests disables bit-test at -O1. */
    inspect_bit_tests_fn(src_2tgt, 1, 0, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT_EQ_INT(n_shl, 0);
    T_ASSERT_EQ_INT(n_shr, 0);
    T_ASSERT_EQ_INT(n_band, 0);

    /* 6. -O0 disables bit-test. */
    inspect_bit_tests_fn(src_2tgt, 0, -1, &n_shl, &n_shr, &n_band, &n_eq, &n_jt);
    T_ASSERT_EQ_INT(n_shl, 0);
    T_ASSERT_EQ_INT(n_shr, 0);
    T_ASSERT_EQ_INT(n_band, 0);
}

/* ---- -fira-share-spill-slots unit tests ---- */

static int inspect_spill_slots_for_fn(const char *src, const char *fn_name,
                                      int opt_level, int share_mode,
                                      int *out_spilled_vals) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<spill>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    opt_set_ira_share_spill_slots(share_mode);

    int slots = -1;
    int nsp_vals = 0;
    for (size_t i = 0; i < ir.functions.len; i++) {
        IRFunction *fn = &ir.functions.data[i];
        if (fn->name && strcmp(fn->name, fn_name) == 0) {
            RAResult *ra = reg_alloc(fn);
            T_ASSERT(ra != NULL);
            slots = ra->num_spill_slots;
            for (int v = 0; v < ra->num_values; v++) {
                if (ra->reg[v] < 0 && ra->spill_slot[v] >= 0)
                    nsp_vals++;
            }
            ra_result_free(ra);
            break;
        }
    }

    opt_set_ira_share_spill_slots(-1);
    ra_set_o1_mode(0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    if (out_spilled_vals) *out_spilled_vals = nsp_vals;
    target_set_current(saved_tgt);
    return slots;
}

#if defined(__x86_64__) && defined(__linux__)
static int compile_and_run_c(const char *src, int opt_level, int share_mode) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<spill_run>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    opt_set_ira_share_spill_slots(share_mode);
    emit_set_object_mode(0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);
    const char *path = "/tmp/fakecc_test_spill_share";
    emit_elf(&em, path);
    emit_module_free(&em);

    opt_set_ira_share_spill_slots(-1);
    ra_set_o1_mode(0);
    codegen_set_o1_mode(0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);

    int rc = system("/tmp/fakecc_test_spill_share");
    remove(path);
    return rc;
}
#endif

static void test_opt_o1_ira_share_spill_slots_disjoint(void) {
    /* Two sequential high-pressure regions separated by opaque calls:
     * all 14 values of region 1 die before region 2 begins, so spill slots
     * from region 1 must be reused by region 2 under -fira-share-spill-slots. */
    const char *src =
        "package main;\n"
        "volatile int gv = 0;\n"
        "__attribute__((noinline)) int opaque(int x) { gv = x; return x * 3 + 1; }\n"
        "__attribute__((noinline)) int f(volatile int *p) {\n"
        "  int a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];\n"
        "  int a4 = p[4], a5 = p[5], a6 = p[6], a7 = p[7];\n"
        "  int a8 = p[8], a9 = p[9], a10 = p[10], a11 = p[11];\n"
        "  int a12 = p[12], a13 = p[13];\n"
        "  int s1 = opaque(a0);\n"
        "  int r1 = s1 + a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7\n"
        "           + a8 + a9 + a10 + a11 + a12 + a13;\n"
        "  int b0 = p[14] + r1, b1 = p[15] + r1, b2 = p[16] + r1, b3 = p[17] + r1;\n"
        "  int b4 = p[18] + r1, b5 = p[19] + r1, b6 = p[20] + r1, b7 = p[21] + r1;\n"
        "  int b8 = p[22] + r1, b9 = p[23] + r1, b10 = p[24] + r1, b11 = p[25] + r1;\n"
        "  int b12 = p[26] + r1, b13 = p[27] + r1;\n"
        "  int s2 = opaque(b0);\n"
        "  int r2 = s2 + b0 + b1 + b2 + b3 + b4 + b5 + b6 + b7\n"
        "           + b8 + b9 + b10 + b11 + b12 + b13;\n"
        "  return r2;\n"
        "}\n"
        "int main(void) {\n"
        "  volatile int arr[28];\n"
        "  for (int i = 0; i < 28; i++) arr[i] = i + 1;\n"
        "  /* sum(a0..a13)=105, s1=1*3+1=4, r1=109.\n"
        "   * b0=15+109=124, s2=124*3+1=373.\n"
        "   * sum(15..28)=301, sum(b0..b13)=301+14*109=1827, r2=2200. */\n"
        "  return f(arr) == 2200 ? 0 : 1;\n"
        "}\n";

    int vals_on = 0, vals_off = 0;
    int slots_on = inspect_spill_slots_for_fn(src, "f", 1, -1, &vals_on);
    int slots_off = inspect_spill_slots_for_fn(src, "f", 1, 0, &vals_off);
    T_ASSERT(vals_on >= 12);
    T_ASSERT_EQ_INT(vals_on, vals_off);
    T_ASSERT(slots_off >= 12);
    /* Disjoint regions must share slots: strictly fewer slots than no-share. */
    T_ASSERT(slots_on < slots_off);
    T_ASSERT(slots_on <= (slots_off * 2) / 3);

    /* -O0 disables sharing by default; explicit -fira-share-spill-slots enables it. */
    int o0_def = inspect_spill_slots_for_fn(src, "f", 0, -1, NULL);
    int o0_off = inspect_spill_slots_for_fn(src, "f", 0, 0, NULL);
    int o0_on  = inspect_spill_slots_for_fn(src, "f", 0, 1, NULL);
    T_ASSERT_EQ_INT(o0_def, o0_off);
    T_ASSERT(o0_on <= o0_def);

#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_c(src, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_c(src, 1, 0), 0);
#endif
}

static void test_opt_o1_ira_share_spill_slots_overlap_and_loop(void) {
    /* 1. Overlapping spills: all 14 values of region 1 remain live across
     * region 2, so none of region 1's spilled values may share a slot with
     * region 2's spilled values. */
    const char *src_overlap =
        "package main;\n"
        "volatile int gv = 0;\n"
        "__attribute__((noinline)) int opaque(int x) { gv = x; return x ^ 7; }\n"
        "__attribute__((noinline)) int g(volatile int *p) {\n"
        "  int a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];\n"
        "  int a4 = p[4], a5 = p[5], a6 = p[6], a7 = p[7];\n"
        "  int a8 = p[8], a9 = p[9], a10 = p[10], a11 = p[11];\n"
        "  int a12 = p[12], a13 = p[13];\n"
        "  int s1 = opaque(a0);\n"
        "  int b0 = p[14] + s1, b1 = p[15] + s1, b2 = p[16] + s1, b3 = p[17] + s1;\n"
        "  int b4 = p[18] + s1, b5 = p[19] + s1, b6 = p[20] + s1, b7 = p[21] + s1;\n"
        "  int b8 = p[22] + s1, b9 = p[23] + s1, b10 = p[24] + s1, b11 = p[25] + s1;\n"
        "  int s2 = opaque(b0);\n"
        "  return s2 + a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7\n"
        "         + a8 + a9 + a10 + a11 + a12 + a13\n"
        "         + b0 + b1 + b2 + b3 + b4 + b5 + b6 + b7\n"
        "         + b8 + b9 + b10 + b11;\n"
        "}\n"
        "int main(void) {\n"
        "  volatile int arr[26];\n"
        "  for (int i = 0; i < 26; i++) arr[i] = i + 1;\n"
        "  /* a0=1, s1=1^7=6, sum(a0..a13)=105.\n"
        "   * b0=15+6=21, s2=21^7=18, sum(15..26)=246, sum(b0..b11)=246+72=318.\n"
        "   * total = 18 + 105 + 318 = 441. */\n"
        "  return g(arr) == 441 ? 0 : 1;\n"
        "}\n";

    int ov_on = 0, ov_off = 0;
    int ov_slots_on = inspect_spill_slots_for_fn(src_overlap, "g", 1, -1, &ov_on);
    int ov_slots_off = inspect_spill_slots_for_fn(src_overlap, "g", 1, 0, &ov_off);
    T_ASSERT(ov_slots_off >= 18);
    /* Every simultaneously live spilled value needs its own slot. */
    T_ASSERT(ov_slots_on >= 18);
    T_ASSERT(ov_slots_on <= ov_slots_off);

#if defined(__x86_64__) && defined(__linux__)
    /* 2. Loop back-edge: values live across the back-edge must interfere with
     * body spills so they are never clobbered on subsequent iterations. */
    const char *src_loop =
        "package main;\n"
        "volatile int gv = 0;\n"
        "__attribute__((noinline)) int opaque(int x) { gv = x; return x + 1; }\n"
        "__attribute__((noinline)) int h(volatile int *p) {\n"
        "  int c0 = p[0], c1 = p[1], c2 = p[2], c3 = p[3];\n"
        "  int c4 = p[4], c5 = p[5], c6 = p[6], c7 = p[7];\n"
        "  int c8 = p[8], c9 = p[9], c10 = p[10], c11 = p[11];\n"
        "  int acc = 0;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    int t0 = p[12] + i, t1 = p[13] + i, t2 = p[14] + i, t3 = p[15] + i;\n"
        "    int t4 = p[16] + i, t5 = p[17] + i, t6 = p[18] + i, t7 = p[19] + i;\n"
        "    int k = opaque(t0);\n"
        "    acc += k + t0 + t1 + t2 + t3 + t4 + t5 + t6 + t7\n"
        "           + c0 + c1 + c2 + c3 + c4 + c5 + c6 + c7\n"
        "           + c8 + c9 + c10 + c11;\n"
        "  }\n"
        "  return acc;\n"
        "}\n"
        "int main(void) {\n"
        "  volatile int arr[20];\n"
        "  for (int i = 0; i < 20; i++) arr[i] = i + 1;\n"
        "  /* sum(c0..c11)=78, sum(13..20)=132, t0=13+i, k=14+i.\n"
        "   * iter i: (14+i) + (132+8*i) + 78 = 224 + 9*i.\n"
        "   * i=0..3: 4*224 + 9*6 = 896 + 54 = 950. */\n"
        "  return h(arr) == 950 ? 0 : 1;\n"
        "}\n";

    T_ASSERT_EQ_INT(compile_and_run_c(src_overlap, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_c(src_loop, 1, -1), 0);
#endif
}

/* ---- main ---- */


/* ---- -finline unit tests ---- */

/* Count direct IR_CALL instructions naming `callee` across the module,
 * and report whether a function named `fn_name` still exists. */
static void inspect_inline_calls(const char *src, int opt_level, int inl_mode,
                                const char *caller_name, const char *callee,
                                int *out_calls, int *out_callee_exists) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<finline>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt_set_inline(inl_mode);
    opt(&ir, opt_level, 0);
    opt_set_inline(-1);

    int calls = 0, exists = 0;
    for (size_t i = 0; i < ir.functions.len; i++) {
        const IRFunction *fn = &ir.functions.data[i];
        if (fn->name && strcmp(fn->name, callee) == 0) exists = 1;
        if (!fn->name || strcmp(fn->name, caller_name) != 0) continue;
        for (size_t k = 0; k < fn->insts.len; k++) {
            const IRInst *in = &fn->insts.data[k];
            if (in->op == IR_CALL && in->call_name && strcmp(in->call_name, callee) == 0)
                calls++;
        }
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    if (out_calls) *out_calls = calls;
    if (out_callee_exists) *out_callee_exists = exists;
}

#if defined(__x86_64__) && defined(__linux__)
static int compile_and_run_inline(const char *src, int opt_level, int inl_mode) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<finline_run>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt_set_inline(inl_mode);
    opt(&ir, opt_level, 0);
    opt_set_inline(-1);

    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    emit_set_object_mode(0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);
    const char *path = "/tmp/fakecc_test_finline";
    emit_elf(&em, path);
    emit_module_free(&em);

    ra_set_o1_mode(0);
    codegen_set_o1_mode(0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);

    int rc = system("/tmp/fakecc_test_finline");
    remove(path);
    return rc;
}
#endif

static void test_opt_o1_finline_extern_inline(void) {
    /* Non-static `inline` function: inlined at -O1 (gcc -finline), the
     * external definition is kept; -O1 -fno-inline keeps the calls. */
    const char *src =
        "package main;\n"
        "inline int add_mul(int a, int b) { return a * b + a; }\n"
        "int use_add_mul(int a, int b) { return add_mul(a, b) + add_mul(b, a); }\n"
        "int main(void) { return use_add_mul(3, 4) == 31 ? 0 : 1; }\n";
    int calls = -1, exists = -1;
    inspect_inline_calls(src, 1, -1, "use_add_mul", "add_mul", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    T_ASSERT_EQ_INT(exists, 1);
    inspect_inline_calls(src, 1, 0, "use_add_mul", "add_mul", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 2);
    inspect_inline_calls(src, 0, -1, "use_add_mul", "add_mul", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 2);
    /* explicit -finline at -O1 */
    inspect_inline_calls(src, 1, 1, "use_add_mul", "add_mul", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);

    /* Non-static non-inline function called several times is not a -O1
     * -finline candidate. */
    const char *src2 =
        "package main;\n"
        "int plain_mul(int a, int b) { return a * b + a; }\n"
        "int use_plain(int a, int b) { return plain_mul(a, b) + plain_mul(b, a); }\n"
        "int main(void) { return use_plain(3, 4) == 31 ? 0 : 1; }\n";
    inspect_inline_calls(src2, 1, -1, "use_plain", "plain_mul", &calls, &exists);
    T_ASSERT(calls >= 1);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, 0), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 0, -1), 0);
#endif
}

static void test_opt_o1_finline_always_inline(void) {
    /* always_inline: inlined regardless of body size, at -O0 and with
     * -fno-inline; nested always_inline callees are expanded too. */
    const char *src =
        "package main;\n"
        "volatile int gv_ai = 0;\n"
        "__attribute__((always_inline)) static inline int ai_inner(int x) {\n"
        "  int s = x;\n"
        "  for (int i = 0; i < 40; i++) { s += i * x; s ^= (s << 3); s -= i; }\n"
        "  gv_ai = s;\n"
        "  return s;\n"
        "}\n"
        "inline int ai_outer(int x) __attribute__((__always_inline__));\n"
        "inline int ai_outer(int x) {\n"
        "  int s = ai_inner(x) + ai_inner(x + 1);\n"
        "  for (int i = 0; i < 40; i++) { s += i ^ x; s ^= (s >> 2); s += 3 * i; }\n"
        "  return s;\n"
        "}\n"
        "int use_ai(int x) { return ai_outer(x) + ai_outer(x + 2); }\n"
        "int main(void) {\n"
        "  int a = use_ai(5);\n"
        "  int b = ai_outer(5) + ai_outer(7);\n"
        "  return (a == b && gv_ai != 0) ? 0 : 1;\n"
        "}\n";
    int calls = -1, exists = -1;
    inspect_inline_calls(src, 1, -1, "use_ai", "ai_outer", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    inspect_inline_calls(src, 1, 0, "use_ai", "ai_outer", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    inspect_inline_calls(src, 0, -1, "use_ai", "ai_outer", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    inspect_inline_calls(src, 0, 0, "use_ai", "ai_outer", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    inspect_inline_calls(src, 0, -1, "ai_outer", "ai_inner", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 0, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, 0), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, -1), 0);
#endif
}

static void test_opt_o1_finline_noinline(void) {
    /* noinline wins over static + single call site (called-once) and over
     * `inline`; also when spelled __noinline__ after the declarator. */
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) static int once_ni(int x) { return x * 3 + 1; }\n"
        "static inline int inl_ni(int x) __attribute__((__noinline__));\n"
        "static inline int inl_ni(int x) { return x * 5 + 2; }\n"
        "int use_ni(int x) { return once_ni(x) + inl_ni(x) + inl_ni(x + 1); }\n"
        "int main(void) { return use_ni(4) == 13 + 22 + 27 ? 0 : 1; }\n";
    int calls = -1, exists = -1;
    inspect_inline_calls(src, 1, -1, "use_ni", "once_ni", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 1);
    inspect_inline_calls(src, 1, -1, "use_ni", "inl_ni", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 2);
    inspect_inline_calls(src, 2, -1, "use_ni", "once_ni", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 1);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 0, -1), 0);
#endif
}

static void test_opt_o1_finline_fnptr(void) {
    /* Non-static inline function whose address is taken: the direct call is
     * inlined, the definition stays for the indirect call. */
    const char *src =
        "package main;\n"
        "inline int fp_add_mul(int a, int b) { return a * b + a; }\n"
        "int (*fp_am)(int, int) = fp_add_mul;\n"
        "int use_fp(int a, int b) { return fp_add_mul(a, b) + fp_am(b, a); }\n"
        "int main(void) { return use_fp(3, 4) == 31 ? 0 : 1; }\n";
    int calls = -1, exists = -1;
    inspect_inline_calls(src, 1, -1, "use_fp", "fp_add_mul", &calls, &exists);
    T_ASSERT_EQ_INT(calls, 0);
    T_ASSERT_EQ_INT(exists, 1);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_inline(src, 0, -1), 0);
#endif
}


/* ---- -ftree-builtin-call-dce unit tests ---- */

/* Count direct IR_CALL instructions naming `callee` inside `caller`. */
static int count_bcdce_calls(const char *src, int opt_level, int bcdce_mode,
                            int math_errno, const char *caller, const char *callee) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<bcdce>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt_set_tree_builtin_call_dce(bcdce_mode);
    opt_set_math_errno(math_errno);
    opt(&ir, opt_level, 0);
    opt_set_tree_builtin_call_dce(-1);
    opt_set_math_errno(1);

    int calls = 0;
    for (size_t i = 0; i < ir.functions.len; i++) {
        const IRFunction *fn = &ir.functions.data[i];
        if (!fn->name || strcmp(fn->name, caller) != 0) continue;
        for (size_t k = 0; k < fn->insts.len; k++) {
            const IRInst *in = &fn->insts.data[k];
            if (in->op == IR_CALL && in->call_name && strcmp(in->call_name, callee) == 0)
                calls++;
        }
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    return calls;
}

#if defined(__x86_64__) && defined(__linux__)
static int compile_and_run_bcdce(const char *src, int opt_level) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<bcdce_run>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    emit_set_object_mode(0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);
    const char *path = "/tmp/fakecc_test_bcdce";
    emit_elf(&em, path);
    emit_module_free(&em);

    ra_set_o1_mode(0);
    codegen_set_o1_mode(0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);

    int rc = system("/tmp/fakecc_test_bcdce");
    remove(path);
    return rc;
}
#endif

static void test_opt_o1_builtin_call_dce_library(void) {
    const char *src =
        "package main;\n"
        "typedef unsigned long size_t;\n"
        "size_t strlen(const char *);\n"
        "int memcmp(const void *, const void *, size_t);\n"
        "int abs(int);\n"
        "double fabs(double);\n"
        "double floor(double);\n"
        "int use_lib(const char *p, const char *q, int x, double d) {\n"
        "    strlen(p); memcmp(p, q, 3); abs(x); fabs(d); floor(d);\n"
        "    return 1;\n"
        "}\n";
    static const char *const callees[] = { "strlen", "memcmp", "fabs", "floor", NULL };
    for (int i = 0; callees[i]; i++) {
        T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_lib", callees[i]), 0);
        T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, 0, 1, "use_lib", callees[i]), 1);
        T_ASSERT_EQ_INT(count_bcdce_calls(src, 0, -1, 1, "use_lib", callees[i]), 1);
    }
    /* abs is expanded inline as a builtin; either way no call remains at -O1. */
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_lib", "abs"), 0);
}

static void test_opt_o1_builtin_call_dce_errno_and_attrs(void) {
    const char *src =
        "package main;\n"
        "double sqrt(double);\n"
        "extern int ext_pure(int) __attribute__((pure));\n"
        "extern int ext_const(int) __attribute__((const));\n"
        "extern int ext_impure(int);\n"
        "int use_errno(double x, int c) {\n"
        "    sqrt(x); ext_pure(c); ext_const(c); ext_impure(c);\n"
        "    return 1;\n"
        "}\n"
        "int use_ksqrt(int c) { sqrt(4.0); sqrt(-1.0); return c; }\n";
    /* sqrt may set errno: kept for a variable argument under -fmath-errno. */
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_errno", "sqrt"), 1);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 0, "use_errno", "sqrt"), 0);
    /* constant argument in domain: no errno possible. */
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_ksqrt", "sqrt"), 1);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_errno", "ext_pure"), 0);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_errno", "ext_const"), 0);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, -1, 1, "use_errno", "ext_impure"), 1);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 1, 0, 1, "use_errno", "ext_pure"), 1);
    T_ASSERT_EQ_INT(count_bcdce_calls(src, 0, -1, 1, "use_errno", "ext_pure"), 1);
}

static void test_opt_o1_builtin_call_dce_same_tu(void) {
    /* Same-TU definition of strlen with side effects must not be treated
     * as the library builtin, and the side effect must actually happen. */
    const char *src =
        "package main;\n"
        "typedef unsigned long size_t;\n"
        "int side;\n"
        "int abs(int x) { side = side + 1; return x < 0 ? -x : x; }\n"
        "size_t strlen(const char *p) { side = side + 10; return 0; }\n"
        "int main(void) {\n"
        "    strlen(\"abc\");\n"
        "    return side == 10 ? 0 : 1;\n"
        "}\n";
    const char *calls =
        "package main;\n"
        "typedef unsigned long size_t;\n"
        "int side;\n"
        "int abs(int x) { side = side + 1; return x < 0 ? -x : x; }\n"
        "size_t strlen(const char *p) { side = side + 10; return 0; }\n"
        "int use_user(const char *p, int x) { abs(x); strlen(p); return side; }\n";
    T_ASSERT_EQ_INT(count_bcdce_calls(calls, 1, -1, 1, "use_user", "strlen"), 1);
    /* abs/labs/llabs are expanded inline by fakecc even when the TU defines
     * them (pre-existing behaviour, relied on by gcc_torture 20021127-1),
     * so a user abs leaves no call; a user abs kept as a call must stay. */
    T_ASSERT(count_bcdce_calls(calls, 1, -1, 1, "use_user", "abs")
             == count_bcdce_calls(calls, 0, -1, 1, "use_user", "abs"));
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#else
    (void)src;
#endif
}


static int count_modref_ops(const char *src, int opt_level, int modref_mode,
                            const char *fn_name, IROpcode op1, IROpcode op2) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<modref>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt_set_ipa_modref(modref_mode);
    opt(&ir, opt_level, 0);
    opt_set_ipa_modref(-1);

    int cnt = 0;
    for (size_t i = 0; i < ir.functions.len; i++) {
        const IRFunction *fn = &ir.functions.data[i];
        if (!fn->name || strcmp(fn->name, fn_name) != 0) continue;
        for (size_t k = 0; k < fn->insts.len; k++) {
            IROpcode op = fn->insts.data[k].op;
            if (op == op1 || op == op2) cnt++;
        }
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    return cnt;
}


/* ------------------------------------------------------------------ */
/* -fipa-profile tests                                                 */
/* ------------------------------------------------------------------ */

static IRModule *ipap_compile_module(const char *src, int opt_level, int mode,
                                     TranslationUnit *tu, TokenArray *tokens) {
    token_array_init(tokens);
    T_ASSERT_EQ_INT(lex(src, "<ipap>", tokens), FAKECC_OK);
    tu_init(tu);
    T_ASSERT_EQ_INT(parse(tokens, tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(tu, 0), FAKECC_OK);
    IRModule *ir = malloc(sizeof(IRModule));
    ir_module_init(ir);
    T_ASSERT_EQ_INT(ir_generate(tu, ir, opt_level == 0), FAKECC_OK);
    opt_set_ipa_profile(mode);
    opt(ir, opt_level, 0);
    opt_set_ipa_profile(-1);
    return ir;
}

static void ipap_free_module(IRModule *ir, TranslationUnit *tu, TokenArray *tokens) {
    ir_module_free(ir);
    free(ir);
    tu_free(tu);
    token_array_free(tokens);
}

static int ipap_count_calls(const IRModule *ir, const char *fn_name,
                            const char *callee) {
    int cnt = 0;
    for (size_t i = 0; i < ir->functions.len; i++) {
        const IRFunction *fn = &ir->functions.data[i];
        if (!fn->name || strcmp(fn->name, fn_name) != 0) continue;
        for (size_t k = 0; k < fn->insts.len; k++) {
            const IRInst *in = &fn->insts.data[k];
            if (in->op == IR_CALL && in->call_callee < 0 && in->call_name
                && strcmp(in->call_name, callee) == 0)
                cnt++;
        }
    }
    return cnt;
}

static int ipap_fn_flag(const IRModule *ir, const char *fn_name, int hot) {
    for (size_t i = 0; i < ir->functions.len; i++) {
        const IRFunction *fn = &ir->functions.data[i];
        if (fn->name && strcmp(fn->name, fn_name) == 0)
            return hot ? fn->ipa_hot : fn->ipa_cold;
    }
    return -1;
}

/* Probability of the edge leaving the first CBR whose successor block
 * (true or false) contains a direct call to CALLEE. */
static int ipap_branch_prob_to_call(const IRModule *ir, const char *fn_name,
                                   const char *callee) {
    for (size_t i = 0; i < ir->functions.len; i++) {
        const IRFunction *fn = &ir->functions.data[i];
        if (!fn->name || strcmp(fn->name, fn_name) != 0) continue;
        CFG cfg;
        cfg_build(&cfg, &fn->insts);
        BranchProfile bp;
        branch_profile_compute(&bp, &cfg, fn);
        int res = -1;
        for (size_t b = 0; b < cfg.num && res < 0; b++) {
            const CFGBlock *bb = &cfg.blocks[b];
            if (bb->end <= bb->start || fn->insts.data[bb->end - 1].op != IR_CBR)
                continue;
            for (size_t si = 0; si < bb->num_succs && res < 0; si++) {
                int s = bb->succs[si];
                if (s < 0 || (size_t)s >= cfg.num) continue;
                const CFGBlock *sb = &cfg.blocks[s];
                for (size_t k = sb->start; k < sb->end; k++) {
                    const IRInst *in = &fn->insts.data[k];
                    if (in->op == IR_CALL && in->call_name
                        && strcmp(in->call_name, callee) == 0) {
                        res = branch_profile_edge_prob(&bp, b, si);
                        break;
                    }
                }
            }
        }
        branch_profile_free(&bp);
        cfg_free(&cfg);
        return res;
    }
    return -1;
}

#if defined(__x86_64__) && defined(__linux__)
static int compile_and_run_ipap(const char *src, int opt_level, int mode) {
    TokenArray tokens;
    TranslationUnit tu;
    IRModule *ir = ipap_compile_module(src, opt_level, mode, &tu, &tokens);
    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    emit_set_object_mode(0);
    EmitModule em;
    emit_module_init(&em);
    codegen(ir, &em, 0);
    const char *path = "/tmp/fakecc_test_ipap";
    emit_elf(&em, path);
    emit_module_free(&em);
    ra_set_o1_mode(0);
    codegen_set_o1_mode(0);
    ipap_free_module(ir, &tu, &tokens);
    int rc = system("/tmp/fakecc_test_ipap");
    remove(path);
    return rc;
}
#endif

static const char *ipap_src_chain =
    "package main;\n"
    "extern void abort(void);\n"
    "__attribute__((cold)) void cerr(void) { abort(); }\n"
    "__attribute__((noinline)) static int cold_inner(int x) { int s = x * 3 + 1; s ^= x >> 2; s += x * 7; s ^= s >> 3; return s; }\n"
    "__attribute__((noinline)) static int cold_outer(int x) { int s = cold_inner(x) + x * 5; s ^= x << 1; s += x * 11; return s; }\n"
    "int hot_caller(int x) {\n"
    "    int s = 0;\n"
    "    for (int i = 0; i < x; i++) s += i;\n"
    "    if (x == -12345) { cerr(); s += cold_outer(x); }\n"
    "    return s;\n"
    "}\n"
    "int main(void) { return hot_caller(10) == 45 ? 0 : 1; }\n";

static void test_opt_o1_ipa_profile_cold_chain(void) {
    TranslationUnit tu;
    TokenArray tokens;
    IRModule *ir = ipap_compile_module(ipap_src_chain, 1, -1, &tu, &tokens);
    /* Explicit cold, and the static helper chain called only from the
     * cold block / cold functions is inferred cold. */
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cerr"), 1);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_outer"), 1);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_inner"), 1);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("hot_caller"), 0);
    T_ASSERT_EQ_INT(ipap_fn_flag(ir, "cold_inner", 0), 1);
    /* Cold helpers are not inlined into the non-cold call site? They are
     * called from a cold block, so calls may be inlined there; the cold
     * classification itself must hold. */
    int p_cold = ipap_branch_prob_to_call(ir, "hot_caller", "cerr");
    if (p_cold >= 0) T_ASSERT(p_cold < BR_PROB_BASE / 2);
    ipap_free_module(ir, &tu, &tokens);

    /* Propagation disabled: helpers are not inferred cold, while the
     * explicit attribute is still honoured. */
    ir = ipap_compile_module(ipap_src_chain, 1, 0, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cerr"), 1);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_outer"), 0);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_inner"), 0);
    ipap_free_module(ir, &tu, &tokens);

    ir = ipap_compile_module(ipap_src_chain, 0, -1, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_outer"), 0);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_inner"), 0);
    ipap_free_module(ir, &tu, &tokens);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_ipap(ipap_src_chain, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_ipap(ipap_src_chain, 1, 0), 0);
    T_ASSERT_EQ_INT(compile_and_run_ipap(ipap_src_chain, 0, -1), 0);
#endif
}

static const char *ipap_src_inline =
    "package main;\n"
    "extern void abort(void);\n"
    "static int cold_helper(int x) { int s = x * 3 + 1; s ^= x >> 2; s += x * 7; s ^= s >> 3; return s; }\n"
    "__attribute__((__cold__)) int cold_entry(int x) { abort(); return x; }\n"
    "int caller(int x) {\n"
    "    int s = cold_helper(x) + cold_helper(x + 1);\n"
    "    if (x < 0) s += cold_entry(x);\n"
    "    return s;\n"
    "}\n"
    "int main(void) { return caller(3) > 0 ? 0 : 1; }\n";

static void test_opt_o1_ipa_profile_no_inline_cold(void) {
    TranslationUnit tu;
    TokenArray tokens;
    /* cold_helper is static, called from hot blocks of caller only on
     * normal paths -> not cold; use explicit cold on a helper instead. */
    const char *src =
        "package main;\n"
        "__attribute__((cold)) static int cold_helper(int x) { int s = x * 3 + 1; s ^= x >> 2; s += x * 7; s ^= s >> 3; return s; }\n"
        "int caller(int x) {\n"
        "    int s = cold_helper(x) + cold_helper(x + 1);\n"
        "    return s;\n"
        "}\n"
        "int main(void) { return caller(3) > 0 ? 0 : 1; }\n";
    IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cold_helper"), 1);
    T_ASSERT(ipap_count_calls(ir, "caller", "cold_helper") >= 1);
    ipap_free_module(ir, &tu, &tokens);

    ir = ipap_compile_module(src, 1, 0, &tu, &tokens);
    T_ASSERT_EQ_INT(ipap_count_calls(ir, "caller", "cold_helper"), 0);
    ipap_free_module(ir, &tu, &tokens);
    (void)ipap_src_inline;
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_ipap(src, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_ipap(src, 1, 0), 0);
#endif
}

static void test_opt_o1_ipa_profile_not_cold_cases(void) {
    TranslationUnit tu;
    TokenArray tokens;
    /* Address taken: cannot infer cold. */
    const char *src_addr =
        "package main;\n"
        "extern void abort(void);\n"
        "__attribute__((cold)) void cerr(void) { abort(); }\n"
        "__attribute__((noinline)) static int helper(int x) { return x * 3 + 1; }\n"
        "static int (*fp)(int) = helper;\n"
        "int hot(int x) {\n"
        "    int s = 0;\n"
        "    if (x == -777) { cerr(); s += helper(x); }\n"
        "    return s + fp(x);\n"
        "}\n"
        "int main(void) { return hot(2) == 7 ? 0 : 1; }\n";
    IRModule *ir = ipap_compile_module(src_addr, 1, -1, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("helper"), 0);
    ipap_free_module(ir, &tu, &tokens);

    /* Called from a hot loop: not cold, gets hot hint. */
    const char *src_loop =
        "package main;\n"
        "extern void abort(void);\n"
        "__attribute__((cold)) void cerr(void) { abort(); }\n"
        "__attribute__((noinline)) static int helper(int x) { return x * 3 + 1; }\n"
        "int hot(int x) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < x; i++) s += helper(i);\n"
        "    if (x == -777) { cerr(); s += helper(x); }\n"
        "    return s;\n"
        "}\n"
        "int main(void) { return hot(2) >= 0 ? 0 : 1; }\n";
    ir = ipap_compile_module(src_loop, 1, -1, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("helper"), 0);
    ipap_free_module(ir, &tu, &tokens);

    /* Explicit hot is never overridden; prototype/definition merge and
     * postfix attributes. */
    const char *src_hot =
        "package main;\n"
        "__attribute__((noinline)) static int helper(int x) __attribute__((__hot__));\n"
        "__attribute__((cold)) void cerr(void);\n"
        "extern void abort(void);\n"
        "void cerr(void) { abort(); }\n"
        "__attribute__((noinline)) static int helper(int x) { return x * 3 + 1; }\n"
        "int hot(int x) { if (x == -777) { cerr(); return helper(x); } return x; }\n"
        "int main(void) { return hot(2) == 2 ? 0 : 1; }\n";
    ir = ipap_compile_module(src_hot, 1, -1, &tu, &tokens);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("helper"), 0);
    T_ASSERT_EQ_INT(ipa_profile_is_hot("helper"), 1);
    T_ASSERT_EQ_INT(ipa_profile_is_cold("cerr"), 1);
    ipap_free_module(ir, &tu, &tokens);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_ipap(src_addr, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_ipap(src_loop, 1, -1), 0);
    T_ASSERT_EQ_INT(compile_and_run_ipap(src_hot, 1, -1), 0);
#endif
}

static void test_opt_o1_ipa_modref_param_noalias_fre_licm(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) void write_p(int *p, int v) { *p = v; }\n"
        "int caller_locals(int n) {\n"
        "    int x = 1;\n"
        "    int y = 42;\n"
        "    int *py = &y;\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        write_p(&x, i);\n"
        "        sum += *py;\n"
        "    }\n"
        "    return sum + x;\n"
        "}\n"
        "int caller_restrict(int * restrict p, int * restrict q) {\n"
        "    int a = *q;\n"
        "    write_p(p, 9);\n"
        "    int b = *q;\n"
        "    return a + b;\n"
        "}\n"
        "int main(void) {\n"
        "    int p = 0, q = 11;\n"
        "    if (caller_locals(4) != 4 * 42 + 3) return 1;\n"
        "    if (caller_restrict(&p, &q) != 22 || p != 9) return 2;\n"
        "    return 0;\n"
        "}\n";
    /* With -fipa-modref, *q is forwarded across write_p(p, 9) -> 1 load.
     * With -fno-ipa-modref, *q must be reloaded after the call -> 2 loads. */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "caller_restrict",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 1);
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, 0, "caller_restrict",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 2);
    T_ASSERT(count_modref_ops(src, 0, -1, "caller_restrict",
                              IR_LOAD_PTR, IR_LOAD_PTR) >= 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}

static void test_opt_o1_ipa_modref_struct_field_offsets(void) {
    const char *src =
        "package main;\n"
        "struct Pair { int a; int b; };\n"
        "__attribute__((noinline)) void write_b(struct Pair *s, int v) { s->b = v; }\n"
        "__attribute__((noinline)) void wrap_write_b(struct Pair *s, int v) { write_b(s, v); }\n"
        "int read_a_across(struct Pair *s) {\n"
        "    int x = s->a;\n"
        "    write_b(s, 7);\n"
        "    int y = s->a;\n"
        "    return x + y;\n"
        "}\n"
        "int read_a_across_transitive(struct Pair *s) {\n"
        "    int x = s->a;\n"
        "    wrap_write_b(s, 9);\n"
        "    int y = s->a;\n"
        "    return x + y;\n"
        "}\n"
        "int read_b_across(struct Pair *s) {\n"
        "    int x = s->b;\n"
        "    write_b(s, 7);\n"
        "    int y = s->b;\n"
        "    return x + y;\n"
        "}\n"
        "int main(void) {\n"
        "    struct Pair p = { 10, 3 };\n"
        "    if (read_a_across(&p) != 20 || p.b != 7) return 1;\n"
        "    if (read_a_across_transitive(&p) != 20 || p.b != 9) return 2;\n"
        "    p.b = 3;\n"
        "    if (read_b_across(&p) != 10 || p.b != 7) return 3;\n"
        "    return 0;\n"
        "}\n";
    /* s->a (offset 0, size 4) is disjoint from s->b (offset 4, size 4):
     * forwarded across both direct and transitive calls under -fipa-modref. */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "read_a_across",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 1);
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "read_a_across_transitive",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 1);
    /* Disabled under -fno-ipa-modref and -O0. */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, 0, "read_a_across",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 2);
    T_ASSERT(count_modref_ops(src, 0, -1, "read_a_across",
                              IR_LOAD_PTR, IR_LOAD_PTR) >= 2);
    /* s->b IS written by write_b: must NOT be forwarded! */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "read_b_across",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}

static void test_opt_o1_ipa_modref_global_dse(void) {
    const char *src =
        "package main;\n"
        "int g1, g2;\n"
        "__attribute__((noinline)) void touch_g1(int v) { g1 = v; }\n"
        "void overwrite_g2(int x, int y) {\n"
        "    g2 = x;\n"
        "    touch_g1(5);\n"
        "    g2 = y;\n"
        "}\n"
        "int main(void) {\n"
        "    overwrite_g2(11, 22);\n"
        "    return (g1 == 5 && g2 == 22) ? 0 : 1;\n"
        "}\n";
    /* touch_g1 neither reads nor writes g2: pre-call g2 = x is dead. */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "overwrite_g2",
                                     IR_STORE_PTR, IR_STORE_PTR), 1);
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, 0, "overwrite_g2",
                                     IR_STORE_PTR, IR_STORE_PTR), 2);
    T_ASSERT(count_modref_ops(src, 0, -1, "overwrite_g2",
                              IR_STORE_PTR, IR_STORE_PTR) >= 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}

static void test_opt_o1_ipa_modref_alias_negative(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) void write_first(int *p, int *q) { *p = *q + 10; }\n"
        "int same_ptr(int *p) {\n"
        "    int a = *p;\n"
        "    write_first(p, p);\n"
        "    int b = *p;\n"
        "    return a + b;\n"
        "}\n"
        "int main(void) {\n"
        "    int x = 5;\n"
        "    if (same_ptr(&x) != 20 || x != 15) return 1;\n"
        "    int y = 5;\n"
        "    int before = y;\n"
        "    write_first(&y, &y);\n"
        "    int after = y;\n"
        "    if (before + after != 20) return 2;\n"
        "    return 0;\n"
        "}\n";
    /* p and q alias the same object: second *p MUST reload. */
    T_ASSERT_EQ_INT(count_modref_ops(src, 1, -1, "same_ptr",
                                     IR_LOAD_PTR, IR_LOAD_PTR), 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}


/* ================================================================== */
/* -fshrink-wrap: general dominator-tree + loop-hoisting tests         */
/* ================================================================== */

static int sw_is_x64_prolog_push(const uint8_t *code, size_t len, size_t pos) {
    if (pos >= len) return 0;
    /* push rbx (0x53) / push rbp (0x55) */
    if (code[pos] == 0x53 || code[pos] == 0x55) return 1;
    /* push r12..r15 (0x41 0x54..0x57) */
    if (pos + 1 < len && code[pos] == 0x41
        && code[pos + 1] >= 0x54 && code[pos + 1] <= 0x57)
        return 1;
    return 0;
}

static void sw_inspect_x64_fn(const char *src, const char *fn_name,
                              int opt_level, int sw_mode,
                              int *starts_with_push, int *bare_rets_before_push,
                              int *found_push) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    *starts_with_push = 0;
    *bare_rets_before_push = 0;
    *found_push = 0;

    opt_set_shrink_wrap(sw_mode);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<shrink_wrap_x64>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    T_ASSERT(sz > 0 && off + sz <= em.text.len);
    const uint8_t *code = (const uint8_t *)em.text.data + off;

    *starts_with_push = sw_is_x64_prolog_push(code, sz, 0);
    size_t first_push = sz;
    for (size_t i = 0; i < sz; i++) {
        if (sw_is_x64_prolog_push(code, sz, i)) {
            first_push = i;
            *found_push = 1;
            break;
        }
    }
    int rets = 0;
    for (size_t i = 0; i < first_push; i++) {
        if (code[i] == 0xC3) rets++;
    }
    *bare_rets_before_push = rets;

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    target_set_current(saved_tgt);
}

#if defined(__x86_64__) && defined(__linux__)
static int sw_compile_and_run(const char *src, int opt_level, int sw_mode) {
    opt_set_shrink_wrap(sw_mode);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    int rc = compile_and_run_bcdce(src, opt_level);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    return rc;
}
#endif

static void test_opt_o1_shrink_wrap_multi_early_chain(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int work(int a, int b, int i) {\n"
        "    return a * 3 + b * 5 + i;\n"
        "}\n"
        "__attribute__((noinline)) int multi_early(int a, int b, int n) {\n"
        "    if (a <= 0) return 0;\n"
        "    if (b <= 0) return -1;\n"
        "    if (a == b) return 1;\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) sum += work(a, b, i);\n"
        "    return sum + a + b;\n"
        "}\n"
        "int main(void) {\n"
        "    if (multi_early(0, 5, 3) != 0) return 1;\n"
        "    if (multi_early(-2, 5, 3) != 0) return 2;\n"
        "    if (multi_early(4, 0, 3) != -1) return 3;\n"
        "    if (multi_early(4, -7, 3) != -1) return 4;\n"
        "    if (multi_early(4, 4, 3) != 1) return 5;\n"
        "    if (multi_early(2, 5, 0) != 7) return 6;\n"
        "    /* work(2,5,0..3) = 31+32+33+34 = 130; +2+5 = 137 */\n"
        "    if (multi_early(2, 5, 4) != 137) return 7;\n"
        "    return 0;\n"
        "}\n";

    int starts_push = 0, bare_rets = 0, has_push = 0;
    sw_inspect_x64_fn(src, "multi_early", 1, -1, &starts_push, &bare_rets, &has_push);
    T_ASSERT_EQ_INT(starts_push, 0);
    T_ASSERT_EQ_INT(has_push, 1);
    T_ASSERT(bare_rets >= 3);

    sw_inspect_x64_fn(src, "multi_early", 1, 0, &starts_push, &bare_rets, &has_push);
    T_ASSERT_EQ_INT(starts_push, 1);
    T_ASSERT_EQ_INT(bare_rets, 0);

    sw_inspect_x64_fn(src, "multi_early", 0, -1, &starts_push, &bare_rets, &has_push);
    T_ASSERT_EQ_INT(starts_push, 1);
    T_ASSERT_EQ_INT(bare_rets, 0);

#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(sw_compile_and_run(src, 1, -1), 0);
    T_ASSERT_EQ_INT(sw_compile_and_run(src, 1, 0), 0);
    T_ASSERT_EQ_INT(sw_compile_and_run(src, 0, -1), 0);
#endif
}

static void test_opt_o1_shrink_wrap_loop_hoist(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int step(int x, int i, int n) {\n"
        "    return x + i * 2 + n;\n"
        "}\n"
        "__attribute__((noinline)) int loop_no_early(int n, int x) {\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        if (x > 0) sum += step(x, i, n);\n"
        "        else sum += i;\n"
        "    }\n"
        "    return sum;\n"
        "}\n"
        "__attribute__((noinline)) int loop_with_early(int n, int x) {\n"
        "    if (n <= 0) return -9;\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        if (x > 0) sum += step(x, i, n);\n"
        "        else sum += i;\n"
        "    }\n"
        "    return sum;\n"
        "}\n"
        "int main(void) {\n"
        "    int exp_pos = 0;\n"
        "    for (int i = 0; i < 100; i++) exp_pos += (3 + i * 2 + 100);\n"
        "    int exp_neg = 0;\n"
        "    for (int i = 0; i < 100; i++) exp_neg += i;\n"
        "    if (loop_no_early(100, 3) != exp_pos) return 1;\n"
        "    if (loop_no_early(100, 0) != exp_neg) return 2;\n"
        "    if (loop_with_early(0, 3) != -9) return 3;\n"
        "    if (loop_with_early(-5, 3) != -9) return 4;\n"
        "    if (loop_with_early(100, 3) != exp_pos) return 5;\n"
        "    if (loop_with_early(100, 0) != exp_neg) return 6;\n"
        "    return 0;\n"
        "}\n";

    int starts_push = 0, bare_rets = 0, has_push = 0;
    sw_inspect_x64_fn(src, "loop_no_early", 1, -1, &starts_push, &bare_rets, &has_push);
    T_ASSERT_EQ_INT(starts_push, 1);

    sw_inspect_x64_fn(src, "loop_with_early", 1, -1, &starts_push, &bare_rets, &has_push);
    T_ASSERT_EQ_INT(starts_push, 0);
    T_ASSERT_EQ_INT(has_push, 1);

#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(sw_compile_and_run(src, 1, -1), 0);
    T_ASSERT_EQ_INT(sw_compile_and_run(src, 1, 0), 0);
#endif
}

static void sw_inspect_arm64_fn(const char *src, const char *fn_name,
                                int opt_level, int sw_mode,
                                int *starts_with_stp, int *bare_rets_before_stp,
                                int *found_stp) {
    *starts_with_stp = 0;
    *bare_rets_before_stp = 0;
    *found_stp = 0;

    const TargetDesc *saved = target_current();
    target_set_current(target_arm64_macos());
    emit_set_object_mode(1);
    opt_set_shrink_wrap(sw_mode);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<shrink_wrap_a64>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    T_ASSERT(sz >= 4 && (sz & 3u) == 0 && off + sz <= em.text.len);
    size_t nw = sz / 4u;

    size_t first_stp = nw;
    for (size_t i = 0; i < nw; i++) {
        uint32_t w;
        memcpy(&w, em.text.data + off + i * 4u, 4);
        /* Frame prologue: stp x29, x30, [sp, #-N]! OR sub sp, sp, #imm
         * OR pre-indexed SP store (folded by -fauto-inc-dec under -fomit-frame-pointer). */
        if ((w & 0xffc07fffu) == 0xa9807bfdu ||
            (w & 0xff8003ffu) == 0xd10003ffu ||
            (w & 0x7fc003e0u) == 0x298003e0u ||
            (w & 0x3fe00fe0u) == 0x38000fe0u) {
            first_stp = i;
            *found_stp = 1;
            break;
        }
    }
    *starts_with_stp = (first_stp == 0);
    int rets = 0;
    for (size_t i = 0; i < first_stp; i++) {
        uint32_t w;
        memcpy(&w, em.text.data + off + i * 4u, 4);
        if (w == 0xd65f03c0u) rets++;
    }
    *bare_rets_before_stp = rets;

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    emit_set_object_mode(0);
    target_set_current(saved);
}

static void test_opt_o1_shrink_wrap_arm64(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int work(int a, int b, int i) {\n"
        "    return a * 3 + b * 5 + i;\n"
        "}\n"
        "int multi_early(int a, int b, int n) {\n"
        "    if (a <= 0) return 0;\n"
        "    if (b <= 0) return -1;\n"
        "    if (a == b) return 1;\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) sum += work(a, b, i);\n"
        "    return sum + a + b;\n"
        "}\n";

    int starts_stp = 0, bare_rets = 0, has_stp = 0;
    sw_inspect_arm64_fn(src, "multi_early", 1, -1, &starts_stp, &bare_rets, &has_stp);
    T_ASSERT_EQ_INT(starts_stp, 0);
    T_ASSERT_EQ_INT(has_stp, 1);
    T_ASSERT(bare_rets >= 3);

    sw_inspect_arm64_fn(src, "multi_early", 1, 0, &starts_stp, &bare_rets, &has_stp);
    T_ASSERT_EQ_INT(starts_stp, 1);
    T_ASSERT_EQ_INT(bare_rets, 0);
}



/* ================================================================== */
/* ARM64 -fcompare-elim, -fcprop-registers, -fomit-frame-pointer      */
/* ================================================================== */

typedef struct {
    int n_words;
    int n_adds_subs;
    int n_ands;
    int n_cmp_zero;
    int n_gp_mov;
    int n_fp_mov;
    int n_stp_fp_lr;
    int n_mov_fp_sp;
    int n_sub_sp;
    int n_ret;
} A64FnStats;

static void inspect_arm64_fn_stats(const char *src, const char *fn_name,
                                   int opt_level, int cmp_elim, int cprop,
                                   int omit_fp, A64FnStats *st) {
    memset(st, 0, sizeof(*st));
    const TargetDesc *saved = target_current();
    target_set_current(target_arm64_macos());
    emit_set_object_mode(1);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    opt_set_compare_elim(cmp_elim);
    opt_set_cprop_registers(cprop);
    opt_set_omit_frame_pointer(omit_fp);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<arm64_o1_passes>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    T_ASSERT(sz >= 4 && (sz & 3u) == 0 && off + sz <= em.text.len);
    size_t nw = sz / 4u;
    st->n_words = (int)nw;

    for (size_t i = 0; i < nw; i++) {
        uint32_t w;
        memcpy(&w, em.text.data + off + i * 4u, 4);
        if ((w & 0x7FFFFC1Fu) == 0x7100001Fu) st->n_cmp_zero++;
        else if (((w & 0x3F800000u) == 0x31000000u ||
                  (w & 0x3F200000u) == 0x2B000000u) && (w & 31u) < 31u)
            st->n_adds_subs++;
        else if (((w & 0x7F800000u) == 0x72000000u ||
                  (w & 0x7F200000u) == 0x6A000000u) && (w & 31u) < 31u)
            st->n_ands++;
        if ((w & 0x7FE0FFE0u) == 0x2A0003E0u && (w & 31u) < 31u && ((w >> 16) & 31u) < 31u)
            st->n_gp_mov++;
        if ((w & 0xFFFFFC00u) == 0x1E204000u || (w & 0xFFFFFC00u) == 0x1E604000u)
            st->n_fp_mov++;
        if ((w & 0xFFC07FFFu) == 0xA9807BFDu) st->n_stp_fp_lr++;
        if (w == 0x910003FDu) st->n_mov_fp_sp++;
        if ((w & 0xFF8003FFu) == 0xD10003FFu) st->n_sub_sp++;
        if (w == 0xD65F03C0u) st->n_ret++;
    }

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_compare_elim(-1);
    opt_set_cprop_registers(-1);
    opt_set_omit_frame_pointer(-1);
    codegen_set_o1_mode(0);
    emit_set_object_mode(0);
    target_set_current(saved);
}

static void test_opt_o1_compare_elim_arm64(void) {
    const char *src =
        "package main;\n"
        "int add_neg(int a, int b) {\n"
        "    int c = a + b;\n"
        "    if (c < 0) return 1;\n"
        "    return c;\n"
        "}\n"
        "int and_nz(int a, int b) {\n"
        "    int c = a & b;\n"
        "    if (c != 0) return c;\n"
        "    return 42;\n"
        "}\n"
        "int add_le_safe(int a, int b) {\n"
        "    int c = a + b;\n"
        "    if (c <= 0) return 1;\n"
        "    return c;\n"
        "}\n";

    A64FnStats on, off;
    inspect_arm64_fn_stats(src, "add_neg", 1, 1, -1, -1, &on);
    inspect_arm64_fn_stats(src, "add_neg", 1, 0, -1, -1, &off);
    T_ASSERT(on.n_adds_subs >= 1);
    T_ASSERT_EQ_INT(on.n_cmp_zero, 0);
    T_ASSERT_EQ_INT(off.n_adds_subs, 0);
    T_ASSERT(off.n_cmp_zero >= 1);

    inspect_arm64_fn_stats(src, "and_nz", 1, 1, -1, -1, &on);
    inspect_arm64_fn_stats(src, "and_nz", 1, 0, -1, -1, &off);
    T_ASSERT(on.n_ands >= 1);
    T_ASSERT_EQ_INT(on.n_cmp_zero, 0);
    T_ASSERT_EQ_INT(off.n_ands, 0);

    /* LE after ADD depends on V==0 -> must NOT eliminate cmp #0 */
    inspect_arm64_fn_stats(src, "add_le_safe", 1, 1, -1, -1, &on);
    T_ASSERT_EQ_INT(on.n_adds_subs, 0);
    T_ASSERT(on.n_cmp_zero >= 1);
}

static void test_opt_o1_cprop_registers_arm64(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int sink(int x) { return x + 1; }\n"
        "int chain(int a, int b) {\n"
        "    int x = a + b;\n"
        "    int y = sink(x);\n"
        "    return x + y;\n"
        "}\n";

    A64FnStats on, off;
    inspect_arm64_fn_stats(src, "chain", 1, -1, 1, -1, &on);
    inspect_arm64_fn_stats(src, "chain", 1, -1, 0, -1, &off);
    T_ASSERT(on.n_gp_mov <= off.n_gp_mov);
    T_ASSERT(on.n_words <= off.n_words);
}

static void test_opt_o1_omit_frame_pointer_arm64(void) {
    const char *src =
        "package main;\n"
        "int leaf_add(int a, int b) { return a + b; }\n"
        "__attribute__((noinline)) int callee(int x) { return x * 3; }\n"
        "int nonleaf_sw(int a, int b) {\n"
        "    if (a <= 0) return b;\n"
        "    return callee(a) + b;\n"
        "}\n"
        "int with_vla(int n) {\n"
        "    int arr[n];\n"
        "    arr[0] = n;\n"
        "    return arr[0];\n"
        "}\n"
        "int with_varargs(int n, ...) { return n; }\n";

    A64FnStats on, off;
    /* Pure leaf: zero prologue/epilogue when omit-fp is on */
    inspect_arm64_fn_stats(src, "leaf_add", 1, -1, -1, 1, &on);
    inspect_arm64_fn_stats(src, "leaf_add", 1, -1, -1, 0, &off);
    T_ASSERT_EQ_INT(on.n_stp_fp_lr, 0);
    T_ASSERT_EQ_INT(on.n_mov_fp_sp, 0);
    T_ASSERT_EQ_INT(on.n_sub_sp, 0);
    T_ASSERT(on.n_words + 4 <= off.n_words);
    T_ASSERT(off.n_stp_fp_lr >= 1);
    T_ASSERT(off.n_mov_fp_sp >= 1);

    /* Non-leaf with shrink-wrap on arm64-macos: Apple ABI retains x29/x30
     * frame record for non-leaf functions while still shrink-wrapping early returns */
    inspect_arm64_fn_stats(src, "nonleaf_sw", 1, -1, -1, 1, &on);
    T_ASSERT(on.n_stp_fp_lr >= 1);
    T_ASSERT(on.n_mov_fp_sp >= 1);
    T_ASSERT(on.n_ret >= 2);

    /* VLA / dynamic alloca: MUST retain x29 frame pointer */
    inspect_arm64_fn_stats(src, "with_vla", 1, -1, -1, 1, &on);
    T_ASSERT(on.n_stp_fp_lr >= 1);
    T_ASSERT(on.n_mov_fp_sp >= 1);

    /* Variadic function: MUST retain x29 frame pointer */
    inspect_arm64_fn_stats(src, "with_varargs", 1, -1, -1, 1, &on);
    T_ASSERT(on.n_stp_fp_lr >= 1);
    T_ASSERT(on.n_mov_fp_sp >= 1);
}

typedef struct {
    size_t n_bytes;
    int n_sp_adj;
    int n_cmov;
    int n_jcc;
} X64FnStats;

static void inspect_x64_fn_stats(const char *src, const char *fn_name,
                                 int opt_level,
                                 int combine_sp_mode, int dse_mode,
                                 int ifconv2_mode,
                                 X64FnStats *st) {
    memset(st, 0, sizeof(*st));
    const TargetDesc *saved = target_current();
    target_set_current(target_x86_64_linux());
    emit_set_object_mode(1);
    codegen_set_o1_mode(opt_level >= 1 ? 1 : 0);
    opt_set_combine_stack_adjustments(combine_sp_mode);
    opt_set_dse(dse_mode);
    opt_set_if_conversion2(ifconv2_mode);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<x64_post_test>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_idx = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_idx >= 0);
    size_t start = em.syms[sym_idx].value;
    size_t n = em.syms[sym_idx].size;
    T_ASSERT(n > 0 && start + n <= em.text.len);
    st->n_bytes = n;
    const uint8_t *p = (const uint8_t *)em.text.data + start;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == 0x48 && i + 2 < n &&
            ((p[i + 1] == 0x83 && (p[i + 2] == 0xEC || p[i + 2] == 0xC4)) ||
             (p[i + 1] == 0x81 && (p[i + 2] == 0xEC || p[i + 2] == 0xC4)) ||
             (p[i + 1] == 0x8D && (p[i + 2] == 0x64 || p[i + 2] == 0xA4) &&
              i + 3 < n && p[i + 3] == 0x24))) {
            st->n_sp_adj++;
        }
        if (p[i] == 0x0F && i + 1 < n && (p[i + 1] & 0xF0) == 0x40)
            st->n_cmov++;
        if (p[i] == 0x0F && i + 1 < n && (p[i + 1] & 0xF0) == 0x80)
            st->n_jcc++;
    }

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_combine_stack_adjustments(-1);
    opt_set_dse(-1);
    opt_set_if_conversion2(-1);
    codegen_set_o1_mode(0);
    emit_set_object_mode(0);
    target_set_current(saved);
}

static void test_opt_o1_combine_stack_adjustments(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int sink8(int a, int b, int c, int d,\n"
        "                                    int e, int f, int g, int h) {\n"
        "    return a + b + c + d + e + f + g + h;\n"
        "}\n"
        "int two_calls(int x) {\n"
        "    int r1 = sink8(x, 1, 2, 3, 4, 5, 6, 7);\n"
        "    int r2 = sink8(r1, 1, 2, 3, 4, 5, 6, 8);\n"
        "    return r2;\n"
        "}\n";

    X64FnStats on, off;
    inspect_x64_fn_stats(src, "two_calls", 1, 1, -1, -1, &on);
    inspect_x64_fn_stats(src, "two_calls", 1, 0, -1, -1, &off);
    T_ASSERT(on.n_sp_adj < off.n_sp_adj);
    T_ASSERT(on.n_bytes < off.n_bytes);

    opt_set_combine_stack_adjustments(1);
    A64FnStats aon, aoff;
    inspect_arm64_fn_stats(src, "two_calls", 1, -1, -1, -1, &aon);
    opt_set_combine_stack_adjustments(0);
    inspect_arm64_fn_stats(src, "two_calls", 1, -1, -1, -1, &aoff);
    opt_set_combine_stack_adjustments(-1);
    T_ASSERT(aon.n_words <= aoff.n_words);
}

static void test_opt_o1_post_ra_dse(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int use_ptr(int *p) { return *p; }\n"
        "int addr_taken_safe(int a, int b) {\n"
        "    int x = a;\n"
        "    int r = use_ptr(&x);\n"
        "    x = b;\n"
        "    return r + use_ptr(&x);\n"
        "}\n"
        "int high_pressure(int a, int b, int c, int d, int e, int f) {\n"
        "    int v0 = a + b, v1 = b + c, v2 = c + d, v3 = d + e;\n"
        "    int v4 = e + f, v5 = f + a, v6 = v0 ^ v1, v7 = v2 ^ v3;\n"
        "    int v8 = v4 ^ v5, v9 = v6 + v7, v10 = v7 + v8, v11 = v8 + v9;\n"
        "    int v12 = v9 ^ v10, v13 = v10 ^ v11, v14 = v11 + v12;\n"
        "    return v0+v1+v2+v3+v4+v5+v6+v7+v8+v9+v10+v11+v12+v13+v14;\n"
        "}\n";

    X64FnStats on, off;
    inspect_x64_fn_stats(src, "addr_taken_safe", 1, -1, 1, -1, &on);
    inspect_x64_fn_stats(src, "addr_taken_safe", 1, -1, 0, -1, &off);
    T_ASSERT_EQ_INT(on.n_bytes, off.n_bytes);

    inspect_x64_fn_stats(src, "high_pressure", 1, -1, 1, -1, &on);
    inspect_x64_fn_stats(src, "high_pressure", 1, -1, 0, -1, &off);
    T_ASSERT(on.n_bytes <= off.n_bytes);

    opt_set_dse(1);
    A64FnStats aon, aoff;
    inspect_arm64_fn_stats(src, "high_pressure", 1, -1, -1, -1, &aon);
    opt_set_dse(0);
    inspect_arm64_fn_stats(src, "high_pressure", 1, -1, -1, -1, &aoff);
    opt_set_dse(-1);
    T_ASSERT(aon.n_words <= aoff.n_words);
}

static void test_opt_o1_if_conversion2(void) {
    const char *src =
        "package main;\n"
        "int safe_sel(int cond, int a, int b) {\n"
        "    int r = b;\n"
        "    if (cond > 0) r = a;\n"
        "    return r;\n"
        "}\n"
        "int unsafe_deref(int *p, int fallback) {\n"
        "    int r = fallback;\n"
        "    if (p) r = *p;\n"
        "    return r;\n"
        "}\n"
        "int unsafe_div(int a, int b) {\n"
        "    int r = 0;\n"
        "    if (b != 0) r = a / b;\n"
        "    return r;\n"
        "}\n";

    X64FnStats on, off;
    inspect_x64_fn_stats(src, "safe_sel", 1, -1, -1, 1, &on);
    T_ASSERT(on.n_cmov >= 1);

    inspect_x64_fn_stats(src, "unsafe_deref", 1, -1, -1, 1, &on);
    inspect_x64_fn_stats(src, "unsafe_deref", 1, -1, -1, 0, &off);
    T_ASSERT_EQ_INT(on.n_bytes, off.n_bytes);

    inspect_x64_fn_stats(src, "unsafe_div", 1, -1, -1, 1, &on);
    inspect_x64_fn_stats(src, "unsafe_div", 1, -1, -1, 0, &off);
    T_ASSERT_EQ_INT(on.n_bytes, off.n_bytes);

    opt_set_if_conversion2(1);
    A64FnStats aon, aoff;
    inspect_arm64_fn_stats(src, "unsafe_deref", 1, -1, -1, -1, &aon);
    opt_set_if_conversion2(0);
    inspect_arm64_fn_stats(src, "unsafe_deref", 1, -1, -1, -1, &aoff);
    opt_set_if_conversion2(-1);
    T_ASSERT_EQ_INT(aon.n_words, aoff.n_words);
}

static int count_in_loop_ops(const IRFunction *fn, IROpcode op) {
    CFG cfg;
    cfg_build(&cfg, &fn->insts);
    if (cfg.num < 2) { cfg_free(&cfg); return 0; }
    DomTree dt;
    domtree_build_idom(&dt, &cfg);
    char *in_loop = calloc(cfg.num, 1);
    int *stk = malloc(cfg.num * sizeof(int));
    for (size_t bi = 0; bi < cfg.num; bi++) {
        for (size_t si = 0; si < cfg.blocks[bi].num_succs; si++) {
            int h = cfg.blocks[bi].succs[si];
            if (h < 0 || (size_t)h >= cfg.num || !domtree_dominates(&dt, h, (int)bi))
                continue;
            in_loop[h] = 1;
            size_t sp = 0;
            if (!in_loop[bi]) { in_loop[bi] = 1; stk[sp++] = (int)bi; }
            while (sp > 0) {
                int cur = stk[--sp];
                for (size_t pi = 0; pi < cfg.blocks[cur].num_preds; pi++) {
                    int pr = cfg.blocks[cur].preds[pi];
                    if (pr >= 0 && (size_t)pr < cfg.num && !in_loop[pr]) {
                        in_loop[pr] = 1;
                        stk[sp++] = pr;
                    }
                }
            }
        }
    }
    int cnt = 0;
    for (size_t bi = 0; bi < cfg.num; bi++) {
        if (!in_loop[bi]) continue;
        for (size_t ii = cfg.blocks[bi].start; ii < cfg.blocks[bi].end; ii++)
            if (fn->insts.data[ii].op == op) cnt++;
    }
    free(stk);
    free(in_loop);
    domtree_free(&dt);
    cfg_free(&cfg);
    return cnt;
}

static const IRFunction *find_ir_fn(const IRModule *ir, const char *name) {
    for (size_t i = 0; i < ir->functions.len; i++) {
        if (ir->functions.data[i].name
            && strcmp(ir->functions.data[i].name, name) == 0)
            return &ir->functions.data[i];
    }
    return NULL;
}

static void test_opt_o1_loop_im_global_and_tls_promote(void) {
    const char *src =
        "package main;\n"
        "static int g_ro = 7;\n"
        "static int g_rw = 10;\n"
        "static short g_short = 3;\n"
        "static __thread int tls_ro = 5;\n"
        "static __thread int tls_rw = 2;\n"
        "static __thread int tls_arr[64];\n"
        "__attribute__((noinline)) int global_ro_loop(int n) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) s += g_ro + i;\n"
        "    return s;\n"
        "}\n"
        "__attribute__((noinline)) void global_rw_loop(int n) {\n"
        "    for (int i = 0; i < n; i++) g_rw += i;\n"
        "}\n"
        "__attribute__((noinline)) void global_short_loop(int n) {\n"
        "    for (int i = 0; i < n; i++) g_short = (short)(g_short + 1);\n"
        "}\n"
        "__attribute__((noinline)) int tls_ro_and_rw_loop(int n) {\n"
        "    for (int i = 0; i < n; i++) tls_rw += tls_ro + i;\n"
        "    return tls_rw;\n"
        "}\n"
        "__attribute__((noinline)) int tls_addr_hoist_loop(int n) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        tls_arr[i & 63] = i;\n"
        "        s += tls_arr[i & 63];\n"
        "    }\n"
        "    return s;\n"
        "}\n"
        "int main(void) {\n"
        "    if (global_ro_loop(10) != 70 + 45) return 1;\n"
        "    global_rw_loop(10);\n"
        "    if (g_rw != 55) return 2;\n"
        "    global_short_loop(10);\n"
        "    if (g_short != 13) return 3;\n"
        "    if (tls_ro_and_rw_loop(10) != 2 + 50 + 45) return 4;\n"
        "    if (tls_addr_hoist_loop(10) != 45) return 5;\n"
        "    return 0;\n"
        "}\n";

    TranslationUnit tu;
    TokenArray tokens;
    IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *f_gro = find_ir_fn(ir, "global_ro_loop");
    const IRFunction *f_grw = find_ir_fn(ir, "global_rw_loop");
    const IRFunction *f_gsh = find_ir_fn(ir, "global_short_loop");
    const IRFunction *f_tls = find_ir_fn(ir, "tls_ro_and_rw_loop");
    const IRFunction *f_tarr = find_ir_fn(ir, "tls_addr_hoist_loop");
    T_ASSERT(f_gro && f_grw && f_gsh && f_tls && f_tarr);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_gro, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_grw, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_grw, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_gsh, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_gsh, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_tls, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_tls, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_tls, IR_GADDR_TLS), 0);
    /* TLS array address must be hoisted out of the loop and CSE'd. */
    T_ASSERT_EQ_INT(count_in_loop_ops(f_tarr, IR_GADDR_TLS), 0);
    ipap_free_module(ir, &tu, &tokens);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
#endif
}

static void test_opt_o1_loop_im_modref_alias_volatile_atomic(void) {
    const char *src =
        "package main;\n"
        "static int g_clean = 1;\n"
        "int g_ext = 1;\n"
        "static int g_alias_target = 1;\n"
        "static volatile int g_vol = 1;\n"
        "static int g_atom = 1;\n"
        "__attribute__((noinline)) int pure_fn(int x) { return x * 3 + 1; }\n"
        "__attribute__((noinline)) void clobber_ext(int v) { g_ext += v; }\n"
        "__attribute__((noinline)) void promote_with_pure_call(int n) {\n"
        "    for (int i = 0; i < n; i++) g_clean += pure_fn(i);\n"
        "}\n"
        "__attribute__((noinline)) void no_promote_writable_call(int n) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        g_ext += 1;\n"
        "        clobber_ext(i);\n"
        "    }\n"
        "}\n"
        "__attribute__((noinline)) void no_promote_ptr_alias(int *p, int n) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        g_alias_target += 1;\n"
        "        *p += 2;\n"
        "    }\n"
        "}\n"
        "__attribute__((noinline)) void promote_disjoint_ptr(int *p, int n) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        g_clean += 1;\n"
        "        *p += 2;\n"
        "    }\n"
        "}\n"
        "__attribute__((noinline)) void no_promote_volatile(int n) {\n"
        "    for (int i = 0; i < n; i++) g_vol += 1;\n"
        "}\n"
        "__attribute__((noinline)) void no_promote_atomic(int n) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        int v = __atomic_load_n(&g_atom, 5);\n"
        "        __atomic_store_n(&g_atom, v + 1, 5);\n"
        "    }\n"
        "}\n"
        "int *leak_alias_target(void) { return &g_alias_target; }\n"
        "int main(void) {\n"
        "    promote_with_pure_call(5);\n"
        "    if (g_clean != 1 + (1+4+7+10+13)) return 1;\n"
        "    no_promote_writable_call(5);\n"
        "    if (g_ext != 1 + 5 + 10) return 2;\n"
        "    no_promote_ptr_alias(leak_alias_target(), 5);\n"
        "    if (g_alias_target != 1 + 15) return 3;\n"
        "    int loc = 0;\n"
        "    promote_disjoint_ptr(&loc, 5);\n"
        "    if (g_clean != 36 + 5 || loc != 10) return 4;\n"
        "    no_promote_volatile(5);\n"
        "    if (g_vol != 6) return 5;\n"
        "    no_promote_atomic(5);\n"
        "    if (g_atom != 6) return 6;\n"
        "    return 0;\n"
        "}\n";

    TranslationUnit tu;
    TokenArray tokens;
    IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *f_pure = find_ir_fn(ir, "promote_with_pure_call");
    const IRFunction *f_wcall = find_ir_fn(ir, "no_promote_writable_call");
    const IRFunction *f_alias = find_ir_fn(ir, "no_promote_ptr_alias");
    const IRFunction *f_disj = find_ir_fn(ir, "promote_disjoint_ptr");
    const IRFunction *f_vol = find_ir_fn(ir, "no_promote_volatile");
    const IRFunction *f_atom = find_ir_fn(ir, "no_promote_atomic");
    T_ASSERT(f_pure && f_wcall && f_alias && f_disj && f_vol && f_atom);
    /* Pure call and non-escaping static vs *p: promoted out of loop. */
    T_ASSERT_EQ_INT(count_in_loop_ops(f_pure, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_pure, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_disj, IR_LOAD_PTR), 1); /* only *p */
    T_ASSERT_EQ_INT(count_in_loop_ops(f_disj, IR_STORE_PTR), 1); /* only *p */
    /* Writable call, aliasing pointer, volatile, atomic: must stay in loop. */
    T_ASSERT(count_in_loop_ops(f_wcall, IR_STORE_PTR) >= 1);
    T_ASSERT(count_in_loop_ops(f_alias, IR_STORE_PTR) >= 2);
    T_ASSERT(count_in_loop_ops(f_vol, IR_STORE_PTR) >= 1);
    T_ASSERT(count_in_loop_ops(f_atom, IR_STORE_PTR) >= 1);
    ipap_free_module(ir, &tu, &tokens);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
#endif
}

static void test_opt_o1_loop_im_cond_store_and_multiexit(void) {
    const char *src =
        "package main;\n"
        "static int g_cond = 100;\n"
        "static int g_multi = 0;\n"
        "static __thread int tls_multi = 10;\n"
        "__attribute__((noinline)) void cond_store_loop(int n, int trig) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        if (i == trig) g_cond = i + 50;\n"
        "    }\n"
        "}\n"
        "__attribute__((noinline)) int multiexit_loop(int n, int stop) {\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        g_multi += i + 1;\n"
        "        tls_multi += 2;\n"
        "        if (i == stop) break;\n"
        "        if (i == stop + 10) return g_multi + tls_multi;\n"
        "    }\n"
        "    return g_multi + tls_multi;\n"
        "}\n"
        "int main(void) {\n"
        "    /* Condition never fires: g_cond must remain 100 (and no store). */\n"
        "    cond_store_loop(10, -1);\n"
        "    if (g_cond != 100) return 1;\n"
        "    /* Condition fires at i==4: g_cond becomes 54. */\n"
        "    cond_store_loop(10, 4);\n"
        "    if (g_cond != 54) return 2;\n"
        "    /* Multi-exit break at i==3: 4 trips -> g_multi=1+2+3+4=10, tls=18. */\n"
        "    int r1 = multiexit_loop(10, 3);\n"
        "    if (r1 != 28 || g_multi != 10 || tls_multi != 18) return 3;\n"
        "    /* Multi-exit normal exit (stop=99): 5 trips -> g_multi+=15, tls+=10. */\n"
        "    int r2 = multiexit_loop(5, 99);\n"
        "    if (r2 != 53 || g_multi != 25 || tls_multi != 28) return 4;\n"
        "    return 0;\n"
        "}\n";

    TranslationUnit tu;
    TokenArray tokens;
    IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *f_cond = find_ir_fn(ir, "cond_store_loop");
    const IRFunction *f_multi = find_ir_fn(ir, "multiexit_loop");
    T_ASSERT(f_cond && f_multi);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_cond, IR_STORE_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_multi, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_in_loop_ops(f_multi, IR_STORE_PTR), 0);
    ipap_free_module(ir, &tu, &tokens);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
#endif
}

static void test_opt_o1_fold_mem_offsets(void) {
    /* Verify default switch behavior & explicit overrides */
    opt_set_fold_mem_offsets(-1);
    opt_set_fold_mem_offsets(0);
    T_ASSERT_EQ_INT(opt_fold_mem_offsets_enabled(), 0);
    opt_set_fold_mem_offsets(1);
    T_ASSERT_EQ_INT(opt_fold_mem_offsets_enabled(), 1);
    opt_set_fold_mem_offsets(-1);

    const char *src =
        "package main;\n"
        "int fold_pos_neg(const int *p) {\n"
        "    const int *q = p + 4;\n"
        "    const int *r = p - 2;\n"
        "    return q[0] + q[1] + r[0];\n"
        "}\n"
        "int fold_redef_safe(const int *p, const int *alt) {\n"
        "    const int *q = p + 2;\n"
        "    p = alt;\n"
        "    return *q + *p;\n"
        "}\n"
        "int fold_oob_safe(const char *p, int pick) {\n"
        "    if (pick) {\n"
        "        const char *q = p + 0x100000000LL;\n"
        "        return (int)(long long)(q - p);\n"
        "    }\n"
        "    return (int)p[0];\n"
        "}\n"
        "int fold_flags_safe(const int *p, long long *out_addr) {\n"
        "    long long res = 0;\n"
        "    int ov = __builtin_add_overflow((long long)p, 8LL, &res);\n"
        "    *out_addr = res;\n"
        "    return ov + *(const int *)res;\n"
        "}\n"
        "int main(void) {\n"
        "    int arr[10] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};\n"
        "    if (fold_pos_neg(&arr[3]) != (arr[7] + arr[8] + arr[1])) return 1;\n"
        "    if (fold_redef_safe(&arr[0], &arr[5]) != (arr[2] + arr[5])) return 2;\n"
        "    char ch = 42;\n"
        "    if (fold_oob_safe(&ch, 0) != 42) return 3;\n"
        "    long long addr = 0;\n"
        "    if (fold_flags_safe(&arr[0], &addr) != arr[2]) return 4;\n"
        "    if (addr != (long long)&arr[2]) return 5;\n"
        "    return 0;\n"
        "}\n";

    opt_set_fold_mem_offsets(1);
    X64FnStats xon, xoff;
    inspect_x64_fn_stats(src, "fold_pos_neg", 1, -1, -1, -1, &xon);
    opt_set_fold_mem_offsets(0);
    inspect_x64_fn_stats(src, "fold_pos_neg", 1, -1, -1, -1, &xoff);
    opt_set_fold_mem_offsets(-1);
    T_ASSERT(xon.n_bytes <= xoff.n_bytes);

    opt_set_fold_mem_offsets(1);
    A64FnStats aon, aoff;
    inspect_arm64_fn_stats(src, "fold_pos_neg", 1, -1, -1, -1, &aon);
    opt_set_fold_mem_offsets(0);
    inspect_arm64_fn_stats(src, "fold_pos_neg", 1, -1, -1, -1, &aoff);
    opt_set_fold_mem_offsets(-1);
    T_ASSERT(aon.n_words < aoff.n_words);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_fold_mem_offsets(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_fold_mem_offsets(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_fold_mem_offsets(-1);
#endif
}

static int count_fn_op(const IRFunction *fn, IROpcode op) {
    int n = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op == op) n++;
    }
    return n;
}

static void test_opt_o1_split_wide_types(void) {
    /* Verify switch override behavior */
    opt_set_split_wide_types(0);
    T_ASSERT_EQ_INT(opt_split_wide_types_enabled(), 0);
    opt_set_split_wide_types(1);
    T_ASSERT_EQ_INT(opt_split_wide_types_enabled(), 1);
    opt_set_split_wide_types(-1);

    const char *src =
        "package main;\n"
        "typedef unsigned int u32;\n"
        "typedef unsigned short u16;\n"
        "typedef unsigned long long u64;\n"
        "typedef struct { int a; int b; } Pair;\n"
        "u32 pack_extract_direct(u32 lo, u32 hi) {\n"
        "    u64 v = ((u64)hi << 32) | (u64)lo;\n"
        "    return (u32)v + (u32)(v >> 32);\n"
        "}\n"
        "u32 pack_select_split(int c, u32 a0, u32 b0, u32 a1, u32 b1) {\n"
        "    u64 p0 = ((u64)b0 << 32) | (u64)a0;\n"
        "    u64 p1 = ((u64)b1 << 32) | (u64)a1;\n"
        "    u64 v = c ? p0 : p1;\n"
        "    return (u32)v + (u32)(v >> 32);\n"
        "}\n"
        "int agg_copy_forward(const Pair *src, Pair *dst) {\n"
        "    Pair tmp = *src;\n"
        "    tmp.a += 3;\n"
        "    *dst = tmp;\n"
        "    return tmp.a + tmp.b;\n"
        "}\n"
        "u32 overlap_union_safe(u32 x) {\n"
        "    union { u32 w; unsigned char b[4]; } u;\n"
        "    u.w = x;\n"
        "    return (u32)u.b[1] + ((u32)u.b[2] << 8);\n"
        "}\n"
        "u32 volatile_wide_safe(volatile u64 *p) {\n"
        "    u64 v = *p;\n"
        "    return (u32)v + (u32)(v >> 32);\n"
        "}\n"
        "int main(void) {\n"
        "    if (pack_extract_direct(11, 22) != 33) return 1;\n"
        "    if (pack_select_split(1, 3, 4, 5, 6) != 7) return 2;\n"
        "    if (pack_select_split(0, 3, 4, 5, 6) != 11) return 3;\n"
        "    Pair s = {10, 20}, d = {0, 0};\n"
        "    if (agg_copy_forward(&s, &d) != 33 || d.a != 13 || d.b != 20) return 4;\n"
        "    if (overlap_union_safe(0x11223344u) != 0x2233u) return 5;\n"
        "    volatile u64 vv = 0x0000000500000007ULL;\n"
        "    if (volatile_wide_safe(&vv) != 12) return 6;\n"
        "    return 0;\n"
        "}\n";

    /* Enabled at -O1: pack_extract_direct & pack_select_split eliminate BOR/SHL/SHR;
     * volatile_wide_safe keeps its single 8-byte volatile load! */
    opt_set_split_wide_types(1);
    TranslationUnit tu;
    TokenArray tokens;
    IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *f_dir = find_ir_fn(ir, "pack_extract_direct");
    const IRFunction *f_sel = find_ir_fn(ir, "pack_select_split");
    const IRFunction *f_vol = find_ir_fn(ir, "volatile_wide_safe");
    T_ASSERT(f_dir && f_sel && f_vol);
    T_ASSERT_EQ_INT(count_fn_op(f_dir, IR_BOR), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_dir, IR_SHL), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_dir, IR_SHR), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_sel, IR_BOR), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_sel, IR_SHL), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_sel, IR_SHR), 0);
    T_ASSERT_EQ_INT(count_fn_op(f_vol, IR_LOAD_PTR), 1);
    ipap_free_module(ir, &tu, &tokens);

    /* Disabled with -fno-split-wide-types: pack_select_split keeps its wide ops */
    opt_set_split_wide_types(0);
    IRModule *ir_off = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *f_sel_off = find_ir_fn(ir_off, "pack_select_split");
    T_ASSERT(f_sel_off != NULL);
    T_ASSERT(count_fn_op(f_sel_off, IR_BOR) >= 1);
    ipap_free_module(ir_off, &tu, &tokens);
    opt_set_split_wide_types(-1);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_split_wide_types(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_split_wide_types(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_split_wide_types(-1);
#endif
}

/* ------------------------------------------------------------------ */
/* -fira-hoist-pressure: register-pressure-aware LICM cost model       */
/* ------------------------------------------------------------------ */
static int count_op_in_loop_body(const IRFunction *fn, IROpcode op) {
    /* Locate the innermost backedge (label -> later BR/CBR targeting label)
     * and count occurrences of op inside [label_pos, backedge_pos]. */
    int total = 0;
    for (size_t i = 0; i < fn->insts.len; i++) {
        if (fn->insts.data[i].op != IR_LABEL) continue;
        int lid = (int)fn->insts.data[i].imm;
        size_t back = 0;
        for (size_t j = i + 1; j < fn->insts.len; j++) {
            const IRInst *in = &fn->insts.data[j];
            if ((in->op == IR_BR && (int)in->imm == lid)
                || (in->op == IR_CBR && ((int)in->imm == lid || in->b == lid))) {
                back = j;
            }
        }
        if (back > i) {
            for (size_t k = i; k <= back; k++)
                if (fn->insts.data[k].op == op) total++;
            break;
        }
    }
    return total;
}

static void test_opt_o1_ira_hoist_pressure(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int high_press(int n, volatile int *in, volatile int *out) {\n"
        "    int a0 = in[0], a1 = in[1], a2 = in[2], a3 = in[3];\n"
        "    int a4 = in[4], a5 = in[5], a6 = in[6], a7 = in[7];\n"
        "    int a8 = in[8], a9 = in[9], a10 = in[10], a11 = in[11];\n"
        "    int acc = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        int t0 = a0 + 11;\n"
        "        int t1 = a1 + 22;\n"
        "        int t2 = a2 + 33;\n"
        "        int t3 = a3 + 44;\n"
        "        int t4 = a4 + 55;\n"
        "        int t5 = a5 + 66;\n"
        "        int t6 = a6 + 77;\n"
        "        int t7 = a7 + 88;\n"
        "        int m = i + 3;\n"
        "        acc += (a0 + i) + (t0 & m) + (t0 >> 1) + (a1 + i) + (t1 & m) + (t1 >> 1)\n"
        "             + (a2 + i) + (t2 & m) + (t2 >> 1) + (a3 + i) + (t3 & m) + (t3 >> 1)\n"
        "             + (a4 + i) + (t4 & m) + (t4 >> 1) + (a5 + i) + (t5 & m) + (t5 >> 1)\n"
        "             + (a6 + i) + (t6 & m) + (t6 >> 1) + (a7 + i) + (t7 & m) + (t7 >> 1)\n"
        "             + a8 + a9 + a10 + a11;\n"
        "        *out = acc;\n"
        "    }\n"
        "    return acc;\n"
        "}\n"
        "__attribute__((noinline)) int low_press(int n, int x, int y, volatile int *out) {\n"
        "    int acc = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        int inv = (x * y) + (x / 3);\n"
        "        acc += inv + i;\n"
        "        *out = acc;\n"
        "    }\n"
        "    return acc;\n"
        "}\n"
        "int main(void) {\n"
        "    volatile int arr[12];\n"
        "    for (int k = 0; k < 12; k++) arr[k] = k + 1;\n"
        "    volatile int sink = 0;\n"
        "    int r1 = high_press(5, arr, &sink);\n"
        "    int r2 = low_press(5, 12, 7, &sink);\n"
        "    if (r2 != 450) return 1;\n"
        "    int ref = 0;\n"
        "    for (int i = 0; i < 5; i++) {\n"
        "        int m = i + 3;\n"
        "        ref += (1+i)+((1+11)&m)+((1+11)>>1)+(2+i)+((2+22)&m)+((2+22)>>1)\n"
        "             + (3+i)+((3+33)&m)+((3+33)>>1)+(4+i)+((4+44)&m)+((4+44)>>1)\n"
        "             + (5+i)+((5+55)&m)+((5+55)>>1)+(6+i)+((6+66)&m)+((6+66)>>1)\n"
        "             + (7+i)+((7+77)&m)+((7+77)>>1)+(8+i)+((8+88)&m)+((8+88)>>1)\n"
        "             + 9+10+11+12;\n"
        "    }\n"
        "    if (r1 != ref) return 2;\n"
        "    return 0;\n"
        "}\n";

    TranslationUnit tu;
    TokenArray tokens;

    /* With -fira-hoist-pressure ON (default at -O1): low_press still hoists
     * MUL out of the loop (0 MUL inside loop), while high_press keeps cheap
     * constant-offset ADDs inside the loop (more ADDs in loop than OFF). */
    opt_set_ira_hoist_pressure(1);
    IRModule *ir_on = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *hp_on = find_ir_fn(ir_on, "high_press");
    const IRFunction *lp_on = find_ir_fn(ir_on, "low_press");
    T_ASSERT(hp_on && lp_on);
    int loop_adds_on = count_op_in_loop_body(hp_on, IR_ADD);
    int loop_muls_lp = count_op_in_loop_body(lp_on, IR_MUL);
    T_ASSERT_EQ_INT(loop_muls_lp, 0);
    ipap_free_module(ir_on, &tu, &tokens);

    opt_set_ira_hoist_pressure(0);
    IRModule *ir_off = ipap_compile_module(src, 1, -1, &tu, &tokens);
    const IRFunction *hp_off = find_ir_fn(ir_off, "high_press");
    T_ASSERT(hp_off != NULL);
    int loop_adds_off = count_op_in_loop_body(hp_off, IR_ADD);
    T_ASSERT(loop_adds_on > loop_adds_off);
    ipap_free_module(ir_off, &tu, &tokens);
    opt_set_ira_hoist_pressure(-1);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_ira_hoist_pressure(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ira_hoist_pressure(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ira_hoist_pressure(-1);
#endif
}

/* ------------------------------------------------------------------ */
/* -fira-share-save-slots: call-crossing save slot coloring            */
/* ------------------------------------------------------------------ */
static int inspect_save_slots_for_fn(const char *src, const char *fn_name,
                                     int opt_level, int save_mode,
                                     int float_class, int *out_spilled_vals) {
    const TargetDesc *saved_target = target_current();
    target_set_current(target_x86_64_linux());
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<save_share>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt(&ir, opt_level, 0);

    ra_set_o1_mode(opt_level >= 1 ? 1 : 0);
    opt_set_ira_share_save_slots(save_mode);

    int slots = -1;
    for (size_t i = 0; i < ir.functions.len; i++) {
        IRFunction *fn = &ir.functions.data[i];
        if (!fn->name || strcmp(fn->name, fn_name) != 0) continue;
        RAResult *ra = float_class ? reg_alloc_xmm(fn) : reg_alloc(fn);
        T_ASSERT(ra != NULL);
        slots = ra->num_spill_slots;
        if (out_spilled_vals) {
            int nsp = 0;
            for (int v = 0; v < ra->num_values; v++)
                if (ra->reg[v] < 0 && ra->spill_slot[v] >= 0) nsp++;
            *out_spilled_vals = nsp;
        }
        ra_result_free(ra);
        break;
    }
    T_ASSERT(slots >= 0);

    opt_set_ira_share_save_slots(-1);
    ra_set_o1_mode(0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    target_set_current(saved_target);
    return slots;
}

static void test_opt_o1_ira_share_save_slots(void) {
    const char *src =
        "package main;\n"
        "volatile double gvd = 0.0;\n"
        "__attribute__((noinline)) double poke(double x) { gvd = x; return x * 2.0 + 1.0; }\n"
        "__attribute__((noinline)) double f(volatile double *p) {\n"
        "    double a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];\n"
        "    double s1 = poke(a0);\n"
        "    double r1 = s1 + a0 + a1 + a2 + a3;\n"
        "    double b0 = p[4] + r1, b1 = p[5] + r1, b2 = p[6] + r1, b3 = p[7] + r1;\n"
        "    double s2 = poke(b0);\n"
        "    double r2 = s2 + b0 + b1 + b2 + b3;\n"
        "    double c0 = p[8] + r2, c1 = p[9] + r2, c2 = p[10] + r2, c3 = p[11] + r2;\n"
        "    double s3 = poke(c0);\n"
        "    return s3 + c0 + c1 + c2 + c3;\n"
        "}\n"
        "int main(void) {\n"
        "    volatile double arr[12];\n"
        "    for (int i = 0; i < 12; i++) arr[i] = (double)(i + 1);\n"
        "    double r = f(arr);\n"
        "    return (r == 751.0) ? 0 : 1;\n"
        "}\n";

    int vals_on = 0, vals_off = 0;
    int slots_on = inspect_save_slots_for_fn(src, "f", 1, -1, 1, &vals_on);
    int slots_off = inspect_save_slots_for_fn(src, "f", 1, 0, 1, &vals_off);
    T_ASSERT(vals_on >= 12);
    T_ASSERT_EQ_INT(vals_on, vals_off);
    T_ASSERT(slots_off >= 12);
    T_ASSERT(slots_on < slots_off);
    T_ASSERT(slots_on <= slots_off / 2);

    int o0_def = inspect_save_slots_for_fn(src, "f", 0, -1, 1, NULL);
    int o0_on  = inspect_save_slots_for_fn(src, "f", 0, 1, 1, NULL);
    T_ASSERT(o0_on <= o0_def);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_ira_share_save_slots(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ira_share_save_slots(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ira_share_save_slots(-1);
#endif
}

/* ------------------------------------------------------------------ */
/* -fshrink-wrap-separate: x86-64 and ARM64 per-component wrapping     */
/* ------------------------------------------------------------------ */
static int x64_count_entry_cs_pushes(const char *src, const char *fn_name,
                                     int sw_mode, int sep_mode) {
    const TargetDesc *saved_tgt = target_current();
    target_set_current(target_x86_64_linux());
    emit_set_object_mode(1);
    opt_set_shrink_wrap(sw_mode);
    opt_set_shrink_wrap_separate(sep_mode);
    codegen_set_o1_mode(1);
    ra_set_o1_mode(1);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<sw_sep_x64>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    const uint8_t *code = (const uint8_t *)(em.text.data + off);

    size_t p = 0;
    if (p + 4 <= sz && code[p] == 0x55 && code[p+1] == 0x48
        && code[p+2] == 0x89 && code[p+3] == 0xE5)
        p += 4;
    int pushes = 0;
    while (p < sz) {
        if (code[p] == 0x53) {
            pushes++;
            p += 1;
        } else if (p + 1 < sz && code[p] == 0x41
                   && code[p+1] >= 0x54 && code[p+1] <= 0x57) {
            pushes++;
            p += 2;
        } else {
            break;
        }
    }

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_shrink_wrap_separate(-1);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    ra_set_o1_mode(0);
    emit_set_object_mode(0);
    target_set_current(saved_tgt);
    return pushes;
}

static void test_opt_o1_shrink_wrap_separate_x64(void) {
    codegen_set_o1_mode(1);
    opt_set_shrink_wrap(0);
    opt_set_shrink_wrap_separate(1);
    T_ASSERT_EQ_INT(opt_shrink_wrap_separate_enabled(), 0);
    opt_set_shrink_wrap(1);
    T_ASSERT_EQ_INT(opt_shrink_wrap_separate_enabled(), 1);
    opt_set_shrink_wrap_separate(0);
    T_ASSERT_EQ_INT(opt_shrink_wrap_separate_enabled(), 0);
    opt_set_shrink_wrap(-1);
    opt_set_shrink_wrap_separate(-1);
    codegen_set_o1_mode(0);

    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int step(int x) { return x * 3 + 7; }\n"
        "__attribute__((noinline)) int dispatch(int mode, int a, int b, int c, int n) {\n"
        "    int base = step(mode);\n"
        "    if (mode == 0) return base + 1;\n"
        "    if (mode == 1) {\n"
        "        int sum = base;\n"
        "        for (int i = 0; i < n; i++) {\n"
        "            int u = step(a + i);\n"
        "            int v = step(b + i);\n"
        "            sum += u + v + c;\n"
        "        }\n"
        "        return sum;\n"
        "    }\n"
        "    return base - a;\n"
        "}\n"
        "int main(void) {\n"
        "    if (dispatch(0, 10, 20, 30, 4) != 8) return 1;\n"
        "    if (dispatch(2, 10, 20, 30, 4) != 3) return 2;\n"
        "    if (dispatch(1, 10, 20, 30, 4) != 582) return 3;\n"
        "    return 0;\n"
        "}\n";

    int pushes_sep = x64_count_entry_cs_pushes(src, "dispatch", 1, 1);
    int pushes_off = x64_count_entry_cs_pushes(src, "dispatch", 1, 0);
    T_ASSERT(pushes_off >= 2);
    T_ASSERT(pushes_sep < pushes_off);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_shrink_wrap(1);
    opt_set_shrink_wrap_separate(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_shrink_wrap_separate(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_shrink_wrap(-1);
    opt_set_shrink_wrap_separate(-1);
#endif
}

static int a64_count_entry_cs_saves(const char *src, const char *fn_name,
                                    int sw_mode, int sep_mode) {
    const TargetDesc *saved = target_current();
    target_set_current(target_arm64_macos());
    emit_set_object_mode(1);
    opt_set_shrink_wrap(sw_mode);
    opt_set_shrink_wrap_separate(sep_mode);
    codegen_set_o1_mode(1);
    ra_set_o1_mode(1);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<sw_sep_a64>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, fn_name);
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    T_ASSERT(sz >= 4 && (sz & 3u) == 0 && off + sz <= em.text.len);
    size_t nw = sz / 4u;

    int cs_saves = 0;
    for (size_t i = 0; i < nw; i++) {
        uint32_t w;
        memcpy(&w, em.text.data + off + i * 4u, 4);
        uint32_t op6 = (w >> 26) & 0x3fu;
        if (op6 == 0x05u || op6 == 0x25u || (w & 0xff000010u) == 0x54000000u
            || (w & 0x7e000000u) == 0x34000000u || w == 0xd65f03c0u)
            break;
        if ((w & 0xffc00000u) == 0xa9000000u) {
            unsigned rt1 = w & 31u;
            unsigned rt2 = (w >> 10) & 31u;
            if (rt1 >= 19 && rt1 <= 28) cs_saves++;
            if (rt2 >= 19 && rt2 <= 28) cs_saves++;
        }
        if ((w & 0xffc00000u) == 0xf9000000u) {
            unsigned rt = w & 31u;
            if (rt >= 19 && rt <= 28) cs_saves++;
        }
    }

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_shrink_wrap_separate(-1);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    ra_set_o1_mode(0);
    emit_set_object_mode(0);
    target_set_current(saved);
    return cs_saves;
}

static void test_opt_o1_shrink_wrap_separate_arm64(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int step(int x) { return x * 3 + 7; }\n"
        "__attribute__((noinline)) int dispatch(int mode, int a, int b, int c, int n) {\n"
        "    int base = step(mode);\n"
        "    if (mode == 0) return base + 1;\n"
        "    if (mode == 1) {\n"
        "        int sum = base;\n"
        "        for (int i = 0; i < n; i++) {\n"
        "            int u = step(a + i);\n"
        "            int v = step(b + i);\n"
        "            sum += u + v + c;\n"
        "        }\n"
        "        return sum;\n"
        "    }\n"
        "    return base - a;\n"
        "}\n";

    int saves_sep = a64_count_entry_cs_saves(src, "dispatch", 1, 1);
    int saves_off = a64_count_entry_cs_saves(src, "dispatch", 1, 0);
    T_ASSERT(saves_off >= 2);
    T_ASSERT(saves_sep < saves_off);
}

/* Regression: -fshrink-wrap-separate with omit-fp on an initially empty frame
 * (prologue_stack == 0) must shift component save slots by +8 so the lowest
 * slot does not land at -0x8(%rsp) (the red zone, clobbered by calls). */
static void test_opt_o1_shrink_wrap_separate_empty_frame_no_redzone(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int clobber_stack(int x) {\n"
        "    volatile int buf[8];\n"
        "    for (int i = 0; i < 8; i++) buf[i] = x + i * 17;\n"
        "    return buf[0] + buf[7];\n"
        "}\n"
        "__attribute__((noinline)) int empty_frame_sep(int cond, int a, int b, int c) {\n"
        "    if (cond == 0) return a + 1;\n"
        "    int s = clobber_stack(a);\n"
        "    int t = clobber_stack(b);\n"
        "    int u = clobber_stack(c);\n"
        "    return s + t + u + a * 3 + b * 5 + c * 7;\n"
        "}\n"
        "int main(void) {\n"
        "    if (empty_frame_sep(0, 10, 20, 30) != 11) return 1;\n"
        "    int want = (10 + 10 + 7*17) + (20 + 20 + 7*17) + (30 + 30 + 7*17)\n"
        "             + 10*3 + 20*5 + 30*7;\n"
        "    if (empty_frame_sep(1, 10, 20, 30) != want) return 2;\n"
        "    return 0;\n"
        "}\n";

    /* Verify no negative disp8(%rsp) store/load in emitted x86-64 code:
     * 48/4c 89/8b (44|4c|54|5c|64|6c|74|7c) 24 <neg_i8> */
    emit_set_object_mode(1);
    opt_set_shrink_wrap(1);
    opt_set_shrink_wrap_separate(1);
    codegen_set_o1_mode(1);
    ra_set_o1_mode(1);

    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<sw_sep_redzone>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());

    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, 1, 0);

    EmitModule em;
    emit_module_init(&em);
    codegen(&ir, &em, 0);

    int sym_i = emit_module_find_symbol(&em, "empty_frame_sep");
    T_ASSERT(sym_i >= 0);
    size_t off = em.syms[sym_i].value;
    size_t sz = em.syms[sym_i].size;
    const uint8_t *code = (const uint8_t *)(em.text.data + off);
    int neg_rsp = 0;
    for (size_t i = 0; i + 5 <= sz; i++) {
        if ((code[i] == 0x48 || code[i] == 0x4C)
            && (code[i+1] == 0x89 || code[i+1] == 0x8B)
            && (code[i+2] & 0xC7) == 0x44
            && code[i+3] == 0x24
            && (int8_t)code[i+4] < 0) {
            neg_rsp++;
        }
    }
    T_ASSERT_EQ_INT(neg_rsp, 0);

    emit_module_free(&em);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    opt_set_shrink_wrap_separate(-1);
    opt_set_shrink_wrap(-1);
    codegen_set_o1_mode(0);
    ra_set_o1_mode(0);
    emit_set_object_mode(0);

#if defined(__x86_64__) && defined(__linux__)
    opt_set_shrink_wrap(1);
    opt_set_shrink_wrap_separate(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_shrink_wrap(-1);
    opt_set_shrink_wrap_separate(-1);
#endif
}

/* Regression: spilled IR_ADD fused into alu_cbr_at (ADD -> EQ/NE 0 -> CBR)
 * must keep its spill slot when live across later calls; only rematerialized
 * call-arg ADD(param/frame,imm) may reclaim its spill slot. */
static void test_opt_o1_alu_cbr_spilled_add_survives_call(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int clobber_rax(int x) { return x * 13 + 99; }\n"
        "__attribute__((noinline)) int sum_and_branch(int *cs, int flag, int n) {\n"
        "    int sep_omit = 0;\n"
        "    int cur_cs = cs[0] + cs[1] + cs[2] + cs[3] + cs[4] + cs[5] + cs[6];\n"
        "    if (cur_cs == 0) return 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        (void)clobber_rax(i);\n"
        "        if (flag) sep_omit = (flag == 1);\n"
        "    }\n"
        "    if (n > 0) {\n"
        "        int n_keep = cur_cs - n;\n"
        "        return n_keep * 10 + sep_omit;\n"
        "    }\n"
        "    return cur_cs;\n"
        "}\n"
        "int main(void) {\n"
        "    int a[7] = {1, 1, 1, 1, 1, 0, 0};\n"
        "    int z[7] = {0, 0, 0, 0, 0, 0, 0};\n"
        "    if (sum_and_branch(a, 1, 3) != 21) return 1;\n"
        "    if (sum_and_branch(a, 0, 3) != 20) return 2;\n"
        "    if (sum_and_branch(a, 2, 0) != 5) return 3;\n"
        "    if (sum_and_branch(z, 1, 3) != 0) return 4;\n"
        "    return 0;\n"
        "}\n";

#if defined(__x86_64__) && defined(__linux__)
    opt_set_shrink_wrap(1);
    opt_set_shrink_wrap_separate(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_shrink_wrap_separate(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_shrink_wrap(-1);
    opt_set_shrink_wrap_separate(-1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#else
    (void)src;
#endif
}

static void test_opt_o1_aggressive_loop_optimizations_flags_and_safety(void) {
#if defined(__linux__) && defined(__x86_64__)
    const char *src =
        "package main;\n"
        "int sum_i32(int *a, int n) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) s += a[i];\n"
        "    return s;\n"
        "}\n"
        "int wrap_cnt(int start) {\n"
        "    int c = 0;\n"
        "    for (int i = start; i != start - 1; i++) {\n"
        "        c++;\n"
        "        if (c >= 4) break;\n"
        "    }\n"
        "    return c;\n"
        "}\n"
        "int main(void) {\n"
        "    int a[8];\n"
        "    for (int i = 0; i < 8; i++) a[i] = i + 1;\n"
        "    if (sum_i32(a, 8) != 36) return 1;\n"
        "    if (sum_i32(a, 0) != 0) return 2;\n"
        "    if (wrap_cnt(2147483646) != 4) return 3;\n"
        "    return 0;\n"
        "}\n";
    opt_set_wrapv(0);
    opt_set_aggressive_loop_optimizations(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_aggressive_loop_optimizations(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_aggressive_loop_optimizations(-1);
    opt_set_wrapv(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_wrapv(0);
#endif
}

static void test_opt_o1_ivopts_affine_ptr_and_sharing(void) {
#if defined(__linux__) && defined(__x86_64__)
    const char *src =
        "package main;\n"
        "typedef struct { int a; int b; int c; } Triple;\n"
        "int sum_triples(const Triple *t, int n) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) s += t[i].a + t[i].b * 2 + t[i].c * 3;\n"
        "    return s;\n"
        "}\n"
        "int dot_strided(const int *x, const int *y, int n, int sx, int sy) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) s += x[i * sx] * y[i * sy];\n"
        "    return s;\n"
        "}\n"
        "int sum_row(const int *m, int row, int cols) {\n"
        "    int s = 0;\n"
        "    for (int j = 0; j < cols; j++) s += m[row * cols + j];\n"
        "    return s;\n"
        "}\n"
        "int main(void) {\n"
        "    Triple t[6];\n"
        "    for (int i = 0; i < 6; i++) { t[i].a = i; t[i].b = i + 1; t[i].c = i + 2; }\n"
        "    if (sum_triples(t, 6) != 138) return 1;\n"
        "    int x[12], y[18];\n"
        "    for (int i = 0; i < 12; i++) x[i] = i + 1;\n"
        "    for (int i = 0; i < 18; i++) y[i] = i + 2;\n"
        "    if (dot_strided(x, y, 6, 2, 3) != 447) return 2;\n"
        "    if (sum_row(x, 2, 4) != 42) return 3;\n"
        "    return 0;\n"
        "}\n";
    opt_set_ivopts(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(-1);
#endif
}

static void test_opt_o1_ivopts_widen_and_arm64(void) {
#if defined(__linux__) && defined(__x86_64__)
    const char *src =
        "package main;\n"
        "long sum_widen(const int *a, const int *b, int n) {\n"
        "    long s = 0;\n"
        "    for (int i = 0; i < n; i++) s += (long)a[i] + (long)b[i];\n"
        "    return s;\n"
        "}\n"
        "int main(void) {\n"
        "    int a[8], b[8];\n"
        "    for (int i = 0; i < 8; i++) { a[i] = i * 3; b[i] = i * 5 + 1; }\n"
        "    if (sum_widen(a, b, 8) != 232) return 1;\n"
        "    return 0;\n"
        "}\n";
    opt_set_ivopts(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(-1);
#endif
}

static void test_opt_o1_ivopts_store_iv_value_not_killed(void) {
#if defined(__linux__) && defined(__x86_64__)
    const char *src =
        "package main;\n"
        "void init_maps(int *vmap, int *omap, int nv) {\n"
        "    for (int v = 0; v < nv; v++) { vmap[v] = v; omap[v] = v; }\n"
        "}\n"
        "void init_i64(long *out, int nv) {\n"
        "    for (int v = 0; v < nv; v++) { out[v] = (long)v; }\n"
        "}\n"
        "void init_strided(int *arr, int n, int stride) {\n"
        "    for (int i = 0; i < n; i++) { arr[i * stride] = i; }\n"
        "}\n"
        "int main(void) {\n"
        "    int vm[16], om[16], st[48];\n"
        "    long lout[16];\n"
        "    for (int i = 0; i < 48; i++) st[i] = -1;\n"
        "    init_maps(vm, om, 16);\n"
        "    init_i64(lout, 16);\n"
        "    init_strided(st, 16, 3);\n"
        "    for (int i = 0; i < 16; i++) {\n"
        "        if (vm[i] != i || om[i] != i) return 1;\n"
        "        if (lout[i] != (long)i) return 2;\n"
        "        if (st[i * 3] != i) return 3;\n"
        "    }\n"
        "    return 0;\n"
        "}\n";
    opt_set_ivopts(1);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    opt_set_ivopts(-1);
#endif
}


static int count_ipa_ops(const char *src, int opt_level,
                         int pc_mode, int mr_mode, int ref_mode, int refa_mode,
                         const char *fn_name, IROpcode op1, IROpcode op2) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<ipa>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, opt_level == 0), FAKECC_OK);
    opt_set_ipa_pure_const(pc_mode);
    opt_set_ipa_modref(mr_mode);
    opt_set_ipa_reference(ref_mode);
    opt_set_ipa_reference_addressable(refa_mode);
    opt(&ir, opt_level, 0);
    opt_set_ipa_pure_const(-1);
    opt_set_ipa_modref(-1);
    opt_set_ipa_reference(-1);
    opt_set_ipa_reference_addressable(-1);
    int cnt = 0;
    for (size_t fi = 0; fi < ir.functions.len; fi++) {
        IRFunction *f = &ir.functions.data[fi];
        if (!f->name || strcmp(f->name, fn_name) != 0) continue;
        for (size_t i = 0; i < f->insts.len; i++) {
            IROpcode op = f->insts.data[i].op;
            if (op == op1 || op == op2) cnt++;
        }
        break;
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    return cnt;
}

static void test_opt_o1_ipa_pure_const_callgraph_cse_dce(void) {
    const char *src =
        "package main;\n"
        "struct Pair { int a; int b; };\n"
        "int g_cnt;\n"
        "__attribute__((noinline)) int leaf_const(int x) { return x * 3 + 1; }\n"
        "__attribute__((noinline)) int mid_const(int x) { return leaf_const(x) + leaf_const(x); }\n"
        "__attribute__((noinline)) int leaf_pure_a(struct Pair *s) { return s->a * 2; }\n"
        "__attribute__((noinline)) int mid_pure_a(struct Pair *s) { return leaf_pure_a(s) + 1; }\n"
        "__attribute__((noinline)) void write_b(struct Pair *s, int v) { s->b = v; }\n"
        "__attribute__((noinline)) int impure_inc(int x) { g_cnt += 1; return x + g_cnt; }\n"
        "int test_const_cse_dce(int x, int c) {\n"
        "    int unused = mid_const(x + 1);\n"
        "    (void)unused;\n"
        "    int r = mid_const(x);\n"
        "    if (c) r += mid_const(x);\n"
        "    return r;\n"
        "}\n"
        "int test_pure_modref_cse(struct Pair *s) {\n"
        "    int x = mid_pure_a(s);\n"
        "    write_b(s, 77);\n"
        "    int y = mid_pure_a(s);\n"
        "    return x + y;\n"
        "}\n"
        "int test_impure_neg(int x) {\n"
        "    int a = impure_inc(x);\n"
        "    int b = impure_inc(x);\n"
        "    return a + b;\n"
        "}\n"
        "int main(void) {\n"
        "    struct Pair p = { 5, 1 };\n"
        "    if (test_const_cse_dce(4, 1) != 52) return 1;\n"
        "    if (test_pure_modref_cse(&p) != 22 || p.b != 77) return 2;\n"
        "    g_cnt = 0;\n"
        "    if (test_impure_neg(10) != 23 || g_cnt != 2) return 3;\n"
        "    return 0;\n"
        "}\n";
    /* mid_const: dead call removed + dominated call CSE'd -> 1 IR_CALL. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, -1, -1, -1, "test_const_cse_dce",
                                  IR_CALL, IR_CALL), 1);
    /* With -fno-ipa-pure-const: all 3 calls remain. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 0, -1, -1, -1, "test_const_cse_dce",
                                  IR_CALL, IR_CALL), 3);
    /* mid_pure_a reads only s->a; write_b writes s->b -> 2nd mid_pure_a CSE'd
     * leaving 2 calls (1 mid_pure_a + 1 write_b). */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, 1, -1, -1, "test_pure_modref_cse",
                                  IR_CALL, IR_CALL), 2);
    /* With -fno-ipa-pure-const: both mid_pure_a calls remain (3 calls total). */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 0, 1, -1, -1, "test_pure_modref_cse",
                                  IR_CALL, IR_CALL), 3);
    /* Impure function must NEVER be CSE'd or DCE'd. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, 1, -1, -1, "test_impure_neg",
                                  IR_CALL, IR_CALL), 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}

static void test_opt_o1_ipa_pure_const_nested_licm_and_attrs(void) {
    const char *src =
        "package main;\n"
        "struct Pair { int a; int b; };\n"
        "__attribute__((const)) extern int ext_const_fn(int x);\n"
        "__attribute__((noinline)) int inner_a(struct Pair *s) { return s->a + 3; }\n"
        "__attribute__((noinline)) int outer_a(struct Pair *s) { return inner_a(s) * 2; }\n"
        "__attribute__((noinline)) int wrap_ext_const(int x) { return ext_const_fn(x) + 1; }\n"
        "int loop_nested_pure(struct Pair *s, int n) {\n"
        "    int sum = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        s->b = i;\n"
        "        sum += outer_a(s);\n"
        "    }\n"
        "    return sum;\n"
        "}\n"
        "int ext_const_cse(int x, int c) {\n"
        "    int a = wrap_ext_const(x);\n"
        "    if (c) a += wrap_ext_const(x);\n"
        "    return a;\n"
        "}\n";
    /* wrap_ext_const inherits const from __attribute__((const)) ext_const_fn:
     * dominated call CSE'd -> 1 call under -fipa-pure-const, 2 under -fno. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, -1, -1, -1, "ext_const_cse",
                                  IR_CALL, IR_CALL), 1);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 0, -1, -1, -1, "ext_const_cse",
                                  IR_CALL, IR_CALL), 2);
    /* Verify loop_nested_pure hoists outer_a(s) out of the loop body:
     * the sole IR_CALL in loop_nested_pure appears before the loop store. */
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<ipa_licm>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt_set_ipa_pure_const(1);
    opt_set_ipa_modref(1);
    opt(&ir, 1, 0);
    opt_set_ipa_pure_const(-1);
    opt_set_ipa_modref(-1);
    int call_in_loop = -1;
    for (size_t fi = 0; fi < ir.functions.len; fi++) {
        IRFunction *f = &ir.functions.data[fi];
        if (!f->name || strcmp(f->name, "loop_nested_pure") != 0) continue;
        int seen_store = 0;
        call_in_loop = 0;
        for (size_t i = 0; i < f->insts.len; i++) {
            IROpcode op = f->insts.data[i].op;
            if (op == IR_STORE_PTR) seen_store = 1;
            if (op == IR_CALL && seen_store) call_in_loop = 1;
        }
        break;
    }
    T_ASSERT_EQ_INT(call_in_loop, 0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
}

static void test_opt_o1_ipa_modref_store_fwd_and_ptr_inc(void) {
    const char *src =
        "package main;\n"
        "struct Pair { int a; int b; };\n"
        "__attribute__((noinline)) void write_b(struct Pair *s, int v) { s->b = v; }\n"
        "__attribute__((noinline)) void fill_inc(int *p, int n) {\n"
        "    for (int i = 0; i < n; i++) *p++ = i;\n"
        "}\n"
        "int store_fwd_across(struct Pair *s, int x) {\n"
        "    s->a = x;\n"
        "    write_b(s, 9);\n"
        "    return s->a;\n"
        "}\n"
        "int load_across_ptr_inc(int * restrict a, int * restrict q) {\n"
        "    int v1 = *q;\n"
        "    fill_inc(a, 4);\n"
        "    int v2 = *q;\n"
        "    return v1 + v2;\n"
        "}\n"
        "int main(void) {\n"
        "    struct Pair p = { 0, 0 };\n"
        "    int arr[4] = { 0, 0, 0, 0 };\n"
        "    int q = 13;\n"
        "    if (store_fwd_across(&p, 42) != 42 || p.b != 9) return 1;\n"
        "    if (load_across_ptr_inc(arr, &q) != 26 || arr[3] != 3) return 2;\n"
        "    return 0;\n"
        "}\n";
    /* s->a = x forwarded across write_b(s, 9) -> 0 loads under -fipa-modref,
     * 1 load under -fno-ipa-modref. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, 1, -1, -1, "store_fwd_across",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 0);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, 0, -1, -1, "store_fwd_across",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 1);
    /* fill_inc uses *p++ = i; provenance proves only param 0 is written ->
     * *q forwarded across fill_inc(a, 4) -> 1 load under -fipa-modref,
     * 2 loads under -fno-ipa-modref. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, 1, -1, -1, "load_across_ptr_inc",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 1);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, 0, -1, -1, "load_across_ptr_inc",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 2);
#if defined(__x86_64__) && defined(__linux__)
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 1), 0);
    T_ASSERT_EQ_INT(compile_and_run_bcdce(src, 0), 0);
#endif
}

static void test_opt_o1_ipa_reference_and_addressable_toggles(void) {
    const char *src =
        "package main;\n"
        "extern void ext_opaque(void);\n"
        "static int ro_g[4] = { 7, 11, 13, 17 };\n"
        "static int ne_g = 11;\n"
        "void set_ne(int v) { ne_g = v; }\n"
        "int read_ro_across_ext(int i) {\n"
        "    int a = ro_g[i];\n"
        "    ext_opaque();\n"
        "    int b = ro_g[i];\n"
        "    return a + b;\n"
        "}\n"
        "int read_ne_across_ptr_store(int *p) {\n"
        "    int a = ne_g;\n"
        "    *p = 99;\n"
        "    int b = ne_g;\n"
        "    return a + b;\n"
        "}\n";
    /* -fipa-reference: ro_g is never written and never escapes -> 1 load
     * across ext_opaque(); -fno-ipa-reference -> 2 loads. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, -1, 1, -1, "read_ro_across_ext",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 1);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, -1, 0, -1, "read_ro_across_ext",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 2);
    /* -fipa-reference-addressable: ne_g is static and never address-taken ->
     * *p cannot alias ne_g -> 1 load; -fno-ipa-reference-addressable -> 2 loads. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, -1, -1, 1, "read_ne_across_ptr_store",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 1);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, -1, -1, -1, 0, "read_ne_across_ptr_store",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 2);
}

static void test_opt_o1_ipa_modref_indirect_and_extern_negative(void) {
    const char *src =
        "package main;\n"
        "int g_mut;\n"
        "extern void ext_unknown(int *p);\n"
        "int read_across_ext(int *p) {\n"
        "    int a = *p;\n"
        "    ext_unknown(p);\n"
        "    int b = *p;\n"
        "    return a + b;\n"
        "}\n"
        "int read_across_indirect(void (*fp)(int *), int *p) {\n"
        "    int a = *p;\n"
        "    fp(p);\n"
        "    int b = *p;\n"
        "    return a + b;\n"
        "}\n";
    /* Both unknown external call and indirect call must conservatively reload *p. */
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, 1, 1, 1, "read_across_ext",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 2);
    T_ASSERT_EQ_INT(count_ipa_ops(src, 1, 1, 1, 1, 1, "read_across_indirect",
                                  IR_LOAD_PTR, IR_LOAD_PTR), 2);
}


static int count_ir_ops_in_fn(const char *src, int opt_level,
                              int mdce, int adce, int ldse,
                              int no_bi, int freestanding,
                              const char *fn_name, IROpcode op,
                              const char *call_filter) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<opt_mdce_ldse>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    int saved_no_bi = g_no_builtin;
    g_no_builtin = no_bi;
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt_set_malloc_dce(mdce);
    opt_set_allocation_dce(adce);
    opt_set_lifetime_dse(ldse);
    opt_set_freestanding(freestanding);
    opt(&ir, opt_level, 0);
    opt_set_malloc_dce(-1);
    opt_set_allocation_dce(-1);
    opt_set_lifetime_dse(-1);
    opt_set_freestanding(0);
    g_no_builtin = saved_no_bi;
    int cnt = 0;
    for (size_t fi = 0; fi < ir.functions.len; fi++) {
        IRFunction *f = &ir.functions.data[fi];
        if (!f->name || strcmp(f->name, fn_name) != 0) continue;
        for (size_t i = 0; i < f->insts.len; i++) {
            const IRInst *in = &f->insts.data[i];
            if (in->op != op) continue;
            if (call_filter) {
                if (!in->call_name || strcmp(in->call_name, call_filter) != 0)
                    continue;
            }
            cnt++;
        }
        break;
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    return cnt;
}

static void test_opt_o1_malloc_dce_and_allocation_dce(void) {
    const char *src =
        "package main;\n"
        "extern void *malloc(unsigned long n);\n"
        "extern void *calloc(unsigned long nmemb, unsigned long sz);\n"
        "extern void *realloc(void *p, unsigned long n);\n"
        "extern void *memset(void *s, int c, unsigned long n);\n"
        "extern void free(void *p);\n"
        "void dead_unused_malloc(unsigned long n) {\n"
        "    (void)malloc(n);\n"
        "    (void)calloc(n, 4);\n"
        "    (void)realloc((void *)0, n);\n"
        "}\n"
        "void dead_write_and_free(unsigned long n, int v) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    memset(p, 0, n);\n"
        "    p[0] = v;\n"
        "    p[1] = v + 1;\n"
        "    free(p);\n"
        "}\n"
        "void dead_free_null(void) {\n"
        "    free((void *)0);\n"
        "}\n"
        "void dead_null_guarded_free(unsigned long n) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    if (p) {\n"
        "        *p = 1;\n"
        "        free(p);\n"
        "    }\n"
        "}\n"
        "int live_null_check_return(unsigned long n) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    if (!p) return -1;\n"
        "    *p = 1;\n"
        "    free(p);\n"
        "    return 0;\n"
        "}\n"
        "int *live_escape_return(unsigned long n) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    return p;\n"
        "}\n"
        "int live_loaded_malloc(unsigned long n, int i, int j, int v) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    p[i] = v;\n"
        "    int r = p[j];\n"
        "    free(p);\n"
        "    return r;\n"
        "}\n";

    /* Unused malloc/calloc/realloc(NULL, n): eliminated at -O1, kept at -fno-malloc-dce / -fno-allocation-dce. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 0, "dead_unused_malloc", IR_CALL, NULL), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 0, -1, -1, 0, 0, "dead_unused_malloc", IR_CALL, NULL), 3);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, 0, -1, 0, 0, "dead_unused_malloc", IR_CALL, NULL), 3);

    /* Write-only + memset + free: eliminated at -O1, kept at -fno-malloc-dce / -fno-builtin / -ffreestanding. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 0, "dead_write_and_free", IR_CALL, NULL), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 0, "dead_write_and_free", IR_STORE_PTR, NULL), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 0, -1, -1, 0, 0, "dead_write_and_free", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 1, 0, "dead_write_and_free", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 1, "dead_write_and_free", IR_CALL, "malloc"), 1);

    /* free(NULL): eliminated at -O1, kept at -fno-builtin / -ffreestanding. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 0, "dead_free_null", IR_CALL, "free"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 1, 0, "dead_free_null", IR_CALL, "free"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, -1, 0, 1, "dead_free_null", IR_CALL, "free"), 1);

    /* if (p) { *p = 1; free(p); }: eliminated at -fmalloc-dce=2 (default), kept at =1 and =0. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, -1, -1, 0, 0, "dead_null_guarded_free", IR_CALL, NULL), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 1, -1, -1, 0, 0, "dead_null_guarded_free", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 0, -1, -1, 0, 0, "dead_null_guarded_free", IR_CALL, "malloc"), 1);

    /* Negative: observable NULL check return, escape via return, and live load must stay. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, -1, -1, 0, 0, "live_null_check_return", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, -1, -1, 0, 0, "live_escape_return", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, -1, -1, 0, 0, "live_loaded_malloc", IR_CALL, "malloc"), 1);
}

static void test_opt_o1_malloc_dce_same_tu_redef(void) {
    const char *src =
        "package main;\n"
        "int g_alloc_cnt;\n"
        "__attribute__((noinline)) void *malloc(unsigned long n) {\n"
        "    g_alloc_cnt += (int)n;\n"
        "    return (void *)&g_alloc_cnt;\n"
        "}\n"
        "__attribute__((noinline)) void free(void *p) {\n"
        "    if (p) g_alloc_cnt -= 1;\n"
        "}\n"
        "void call_custom(unsigned long n) {\n"
        "    int *p = (int *)malloc(n);\n"
        "    free(p);\n"
        "}\n";
    /* Same-TU user definitions of malloc/free must NOT be eliminated. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, 1, 2, 0, 0, "call_custom", IR_CALL, "malloc"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, 2, 1, 2, 0, 0, "call_custom", IR_CALL, "free"), 1);
}

static void test_opt_o1_lifetime_dse_alloca_free_and_memset(void) {
    const char *src =
        "package main;\n"
        "extern void free(void *p);\n"
        "extern void *memset(void *s, int c, unsigned long n);\n"
        "extern void ext_escape(int *p);\n"
        "int dead_alloca_cross_block(int c, int x, int idx) {\n"
        "    int buf[4];\n"
        "    if (c) {\n"
        "        buf[idx] = x;\n"
        "        buf[1] = x + 1;\n"
        "    } else {\n"
        "        buf[idx] = x + 2;\n"
        "    }\n"
        "    return c;\n"
        "}\n"
        "int partial_live_alloca(int c, int x) {\n"
        "    int buf[4];\n"
        "    if (c) {\n"
        "        buf[0] = x;\n"
        "        return 0;\n"
        "    }\n"
        "    buf[0] = x + 1;\n"
        "    buf[1] = x + 2;\n"
        "    return buf[0];\n"
        "}\n"
        "void dead_store_before_free(int *p, int v) {\n"
        "    p[0] = v;\n"
        "    p[1] = v + 1;\n"
        "    free(p);\n"
        "}\n"
        "void dead_overwritten_memset(char *p) {\n"
        "    memset(p, 0, 16);\n"
        "    memset(p, 1, 32);\n"
        "}\n"
        "void live_volatile_before_free(volatile int *p) {\n"
        "    *p = 42;\n"
        "    free((void *)p);\n"
        "}\n"
        "void live_escaped_alloca(int x) {\n"
        "    int buf[4];\n"
        "    ext_escape(buf);\n"
        "    buf[0] = x;\n"
        "}\n";

    /* Non-escaping alloca dead across blocks before return: 0 stores under -flifetime-dse, >0 under -fno. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "dead_alloca_cross_block", IR_STORE_PTR, NULL), 0);
    T_ASSERT(count_ir_ops_in_fn(src, 1, -1, -1, 0, 0, 0, "dead_alloca_cross_block", IR_STORE_PTR, NULL) >= 3);

    /* Partial-path: buf[0]=x in c branch is dead before return 0; buf[0]=x+1 is forwarded/dead too. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "partial_live_alloca", IR_STORE_PTR, NULL), 0);

    /* Dead stores before free(p): 0 stores at -flifetime-dse=2, 2 at =1 or =0 or -fno-builtin. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "dead_store_before_free", IR_STORE_PTR, NULL), 0);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 1, 0, 0, "dead_store_before_free", IR_STORE_PTR, NULL), 2);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 0, 0, 0, "dead_store_before_free", IR_STORE_PTR, NULL), 2);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 1, 0, "dead_store_before_free", IR_STORE_PTR, NULL), 2);

    /* Overwritten memset(p, 0, 16) killed by memset(p, 1, 32): 1 call under -flifetime-dse, 2 under -fno. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "dead_overwritten_memset", IR_CALL, "memset"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 0, 0, 0, "dead_overwritten_memset", IR_CALL, "memset"), 2);

    /* Negative: volatile store before free and store to escaped alloca MUST be preserved. */
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "live_volatile_before_free", IR_STORE_PTR, NULL), 1);
    T_ASSERT_EQ_INT(count_ir_ops_in_fn(src, 1, -1, -1, 2, 0, 0, "live_escaped_alloca", IR_STORE_PTR, NULL), 1);
}


/* Helper to compile + opt a C snippet and count IR ops in a named function. */
static int count_ir_ops_simple(const char *src, int opt_level, const char *fn_name,
                               IROpcode op, const char *call_name) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<opt_ahead43>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    int cnt = 0;
    for (size_t i = 0; i < ir.functions.len; i++) {
        IRFunction *fn = &ir.functions.data[i];
        if (!fn->name || strcmp(fn->name, fn_name) != 0) continue;
        for (size_t k = 0; k < fn->insts.len; k++) {
            const IRInst *in = &fn->insts.data[k];
            if (in->op != op) continue;
            if (call_name && (!in->call_name || strcmp(in->call_name, call_name) != 0))
                continue;
            cnt++;
        }
    }
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
    return cnt;
}

static void run_opt_for_ipa_query(const char *src, int opt_level) {
    TokenArray tokens;
    token_array_init(&tokens);
    T_ASSERT_EQ_INT(lex(src, "<opt_ipa_sa>", &tokens), FAKECC_OK);
    TranslationUnit tu;
    tu_init(&tu);
    T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
    T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
    T_ASSERT(!sema_has_errors());
    IRModule ir;
    ir_module_init(&ir);
    T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
    opt(&ir, opt_level, 0);
    ir_module_free(&ir);
    tu_free(&tu);
    token_array_free(&tokens);
}

static void test_opt_o1_ipa_strict_aliasing_tbaa_and_negatives(void) {
    const char *src =
        "package main;\n"
        "static __attribute__((noinline)) void write_ints(int *p, int n) {\n"
        "    for (int i = 0; i < n; i++) p[i] = i;\n"
        "}\n"
        "static __attribute__((noinline)) void write_chars(char *p, int n) {\n"
        "    for (int i = 0; i < n; i++) p[i] = (char)i;\n"
        "}\n"
        "float float_across_int_call(int *ip, float *fp, int n) {\n"
        "    float a = *fp;\n"
        "    write_ints(ip, n);\n"
        "    return a + *fp;\n"
        "}\n"
        "float float_across_char_call(char *cp, float *fp, int n) {\n"
        "    float a = *fp;\n"
        "    write_chars(cp, n);\n"
        "    return a + *fp;\n"
        "}\n"
        "int int_across_int_call(int *a, int *b, int n) {\n"
        "    int x = *b;\n"
        "    write_ints(a, n);\n"
        "    return x + *b;\n"
        "}\n";

    /* With -fstrict-aliasing + -fipa-strict-aliasing: int* write cannot alias float*. */
    opt_set_strict_aliasing(1);
    opt_set_ipa_strict_aliasing(1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "float_across_int_call", IR_LOAD_PTR, NULL), 1);
    /* C11 char* aliases everything, even under strict aliasing. */
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "float_across_char_call", IR_LOAD_PTR, NULL), 2);
    /* Same-type int* vs int* still aliases. */
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "int_across_int_call", IR_LOAD_PTR, NULL), 2);

    /* With -fno-ipa-strict-aliasing: conservative no TBAA in IPA. */
    opt_set_strict_aliasing(1);
    opt_set_ipa_strict_aliasing(0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "float_across_int_call", IR_LOAD_PTR, NULL), 2);

    /* With -fno-strict-aliasing: conservative no TBAA even if -fipa-strict-aliasing is on. */
    opt_set_strict_aliasing(0);
    opt_set_ipa_strict_aliasing(1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "float_across_int_call", IR_LOAD_PTR, NULL), 2);

    opt_set_strict_aliasing(-1);
    opt_set_ipa_strict_aliasing(-1);
}

static void test_opt_o1_ipa_stack_alignment_callgraph_and_negatives(void) {
    const char *src =
        "package main;\n"
        "extern int ext_bar(int x);\n"
        "static __attribute__((noinline)) int leaf_8b(int x) {\n"
        "    int a = x + 1;\n"
        "    return a * 3;\n"
        "}\n"
        "static __attribute__((noinline)) int calls_leaf(int x) {\n"
        "    return leaf_8b(x) + 1;\n"
        "}\n"
        "static __attribute__((noinline)) int calls_ext(int x) {\n"
        "    return ext_bar(x) + 1;\n"
        "}\n"
        "static __attribute__((noinline)) int has_a32(int x) {\n"
        "    __attribute__((aligned(32))) int buf[8];\n"
        "    buf[x & 7] = x;\n"
        "    return buf[(x + 1) & 7];\n"
        "}\n"
        "static __attribute__((noinline)) int calls_a32(int x) {\n"
        "    return has_a32(x) + 2;\n"
        "}\n"
        "int pub_simple(int x) {\n"
        "    return leaf_8b(x);\n"
        "}\n"
        "int entry_pub(int x) {\n"
        "    return calls_leaf(x) + calls_ext(x) + calls_a32(x);\n"
        "}\n";

    opt_set_ipa_stack_alignment(1);
    run_opt_for_ipa_query(src, 1);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("leaf_8b"), 8);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("calls_leaf"), 8);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("calls_ext"), 16);
    T_ASSERT(ipa_fn_required_stack_align("has_a32") >= 32);
    T_ASSERT(ipa_fn_required_stack_align("calls_a32") >= 32);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("pub_simple"), 16);
    T_ASSERT(ipa_fn_required_stack_align("entry_pub") >= 32);

    /* Disabled via -fno-ipa-stack-alignment: always returns 16 conservatively. */
    opt_set_ipa_stack_alignment(0);
    run_opt_for_ipa_query(src, 1);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("leaf_8b"), 16);
    T_ASSERT_EQ_INT(ipa_fn_required_stack_align("calls_leaf"), 16);
    opt_set_ipa_stack_alignment(-1);
}

static void test_opt_o1_inline_atomics_and_no_inline_fallback(void) {
    const char *src =
        "package main;\n"
        "int do_atomics(int *p, int *exp, int v) {\n"
        "    int a = __atomic_load_n(p, 5);\n"
        "    __atomic_store_n(p, v, 5);\n"
        "    int b = __atomic_exchange_n(p, v + 1, 5);\n"
        "    int ok = __atomic_compare_exchange_n(p, exp, v + 2, 0, 5, 5);\n"
        "    int c = __atomic_fetch_add(p, 3, 5);\n"
        "    return a + b + ok + c;\n"
        "}\n";

    /* Default (-finline-atomics): inline native atomics, 0 libatomic calls. */
    opt_set_inline_atomics(-1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_load_4"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_store_4"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_exchange_4"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_compare_exchange_4"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_fetch_add_4"), 0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__fakecc_swp"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__fakecc_cas"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__fakecc_ldadd"), 1);

    /* Explicit -fno-inline-atomics: lower to libatomic runtime calls. */
    opt_set_inline_atomics(0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_load_4"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_store_4"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_exchange_4"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_compare_exchange_4"), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "do_atomics", IR_CALL, "__atomic_fetch_add_4"), 1);
    opt_set_inline_atomics(-1);
}

static void test_opt_o1_function_cse_gvn_and_licm(void) {
    const char *src =
        "package main;\n"
        "extern int target_fn(int x);\n"
        "extern void sink_fp(int (*f)(int));\n"
        "int dup_faddr(int c) {\n"
        "    sink_fp(target_fn);\n"
        "    if (c) sink_fp(target_fn);\n"
        "    sink_fp(target_fn);\n"
        "    return c;\n"
        "}\n";

    /* Default -O1 (-ffunction-cse): GVN merges all 3 IR_FADDR(target_fn) into 1. */
    opt_set_function_cse(-1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "dup_faddr", IR_FADDR, "target_fn"), 1);

    /* -fno-function-cse: all 3 IR_FADDR(target_fn) remain distinct. */
    opt_set_function_cse(0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "dup_faddr", IR_FADDR, "target_fn"), 3);
    opt_set_function_cse(-1);
}

static void test_opt_o1_gcse_lm_global_forward_diamond_loop_and_negatives(void) {
    const char *src =
        "package main;\n"
        "int cross_block_fwd(int *p, int c) {\n"
        "    int a = *p;\n"
        "    int t = 0;\n"
        "    if (c) { t = c + 1; } else { t = c + 2; }\n"
        "    return a + t + *p;\n"
        "}\n"
        "int diamond_load_motion(int *p, int c) {\n"
        "    int r;\n"
        "    if (c) {\n"
        "        r = *p + 10;\n"
        "    } else {\n"
        "        r = *p + 20;\n"
        "    }\n"
        "    return r;\n"
        "}\n"
        "int neg_alias_clobber(int *p, int *q, int c) {\n"
        "    int a = *p;\n"
        "    if (c) { *q = 7; }\n"
        "    return a + *p;\n"
        "}\n"
        "int neg_diamond_overwrite(int *p, int c, int v1, int v2) {\n"
        "    *p = v1;\n"
        "    if (c) { *p = v2; }\n"
        "    return *p;\n"
        "}\n"
        "int neg_volatile(volatile int *vp, int c) {\n"
        "    int a = *vp;\n"
        "    int t = c ? 1 : 2;\n"
        "    return a + t + *vp;\n"
        "}\n";

    /* Default -O1 (-fgcse-lm): cross-block load forwarded & diamond load hoisted to 1 load. */
    opt_set_gcse_lm(-1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "cross_block_fwd", IR_LOAD_PTR, NULL), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "diamond_load_motion", IR_LOAD_PTR, NULL), 1);
    /* Negatives: aliasing store on one branch & volatile MUST keep 2 loads. */
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "neg_alias_clobber", IR_LOAD_PTR, NULL), 2);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "neg_diamond_overwrite", IR_LOAD_PTR, NULL), 1);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "neg_volatile", IR_LOAD_PTR, NULL), 2);

    /* -fno-gcse-lm: diamond_load_motion keeps 2 loads. */
    opt_set_gcse_lm(0);
    T_ASSERT_EQ_INT(count_ir_ops_simple(src, 1, "diamond_load_motion", IR_LOAD_PTR, NULL), 2);
    opt_set_gcse_lm(-1);
}

static void test_opt_o1_reorder_blocks_trace_and_flags(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline, cold)) int cold_err(int x) { return x - 1; }\n"
        "__attribute__((noinline)) int hot_work(int x) { return x * 3 + 1; }\n"
        "int branch_layout(int x) {\n"
        "    if (__builtin_expect(x == 0, 0)) {\n"
        "        return cold_err(x);\n"
        "    }\n"
        "    return hot_work(x);\n"
        "}\n"
        "int switch_safe(int x) {\n"
        "    switch (x) {\n"
        "    case 0: return 10;\n"
        "    case 1: return 20;\n"
        "    case 2: return 30;\n"
        "    case 3: return 40;\n"
        "    default: return -1;\n"
        "    }\n"
        "}\n";

    /* Default -O1 (-freorder-blocks): cold_err call is sunk after hot_work call. */
    opt_set_reorder_blocks(-1);
    {
        TranslationUnit tu;
        TokenArray tokens;
        IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
        const IRFunction *fn = find_ir_fn(ir, "branch_layout");
        T_ASSERT(fn != NULL);
        int cold_pos = -1, hot_pos = -1;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_CALL && in->call_name) {
                if (strcmp(in->call_name, "cold_err") == 0) cold_pos = (int)i;
                if (strcmp(in->call_name, "hot_work") == 0) hot_pos = (int)i;
            }
        }
        T_ASSERT(hot_pos >= 0 && cold_pos >= 0);
        T_ASSERT(hot_pos < cold_pos);
        T_ASSERT(find_ir_fn(ir, "switch_safe") != NULL);
        ir_module_free(ir); free(ir); tu_free(&tu); token_array_free(&tokens);
    }

    /* -fno-reorder-blocks: preserves original order (cold_err before hot_work). */
    opt_set_reorder_blocks(0);
    {
        TranslationUnit tu;
        TokenArray tokens;
        IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
        const IRFunction *fn = find_ir_fn(ir, "branch_layout");
        T_ASSERT(fn != NULL);
        int cold_pos = -1, hot_pos = -1;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_CALL && in->call_name) {
                if (strcmp(in->call_name, "cold_err") == 0) cold_pos = (int)i;
                if (strcmp(in->call_name, "hot_work") == 0) hot_pos = (int)i;
            }
        }
        T_ASSERT(hot_pos >= 0 && cold_pos >= 0);
        T_ASSERT(cold_pos < hot_pos);
        ir_module_free(ir); free(ir); tu_free(&tu); token_array_free(&tokens);
    }
    opt_set_reorder_blocks(-1);
}

static void test_opt_o1_toplevel_reorder_hot_cold_and_flags(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline, cold)) int fn_cold(int x) { return x - 7; }\n"
        "__attribute__((noinline)) int fn_norm(int x) { return x + 1; }\n"
        "__attribute__((noinline, hot)) int fn_hot(int x) { return x * 2; }\n";

    /* Default -O1 (-ftoplevel-reorder): hot -> normal -> cold. */
    opt_set_toplevel_reorder(-1);
    {
        TranslationUnit tu;
        TokenArray tokens;
        IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
        int i_hot = -1, i_norm = -1, i_cold = -1;
        for (size_t i = 0; i < ir->functions.len; i++) {
            const char *nm = ir->functions.data[i].name;
            if (!nm) continue;
            if (strcmp(nm, "fn_hot") == 0) i_hot = (int)i;
            else if (strcmp(nm, "fn_norm") == 0) i_norm = (int)i;
            else if (strcmp(nm, "fn_cold") == 0) i_cold = (int)i;
        }
        T_ASSERT(i_hot >= 0 && i_norm >= 0 && i_cold >= 0);
        T_ASSERT(i_hot < i_norm && i_norm < i_cold);
        ir_module_free(ir); free(ir); tu_free(&tu); token_array_free(&tokens);
    }

    /* -fno-toplevel-reorder: strictly preserves source order cold -> norm -> hot. */
    opt_set_toplevel_reorder(0);
    {
        TranslationUnit tu;
        TokenArray tokens;
        IRModule *ir = ipap_compile_module(src, 1, -1, &tu, &tokens);
        int i_hot = -1, i_norm = -1, i_cold = -1;
        for (size_t i = 0; i < ir->functions.len; i++) {
            const char *nm = ir->functions.data[i].name;
            if (!nm) continue;
            if (strcmp(nm, "fn_hot") == 0) i_hot = (int)i;
            else if (strcmp(nm, "fn_norm") == 0) i_norm = (int)i;
            else if (strcmp(nm, "fn_cold") == 0) i_cold = (int)i;
        }
        T_ASSERT(i_hot >= 0 && i_norm >= 0 && i_cold >= 0);
        T_ASSERT(i_cold < i_norm && i_norm < i_hot);
        ir_module_free(ir); free(ir); tu_free(&tu); token_array_free(&tokens);
    }
    opt_set_toplevel_reorder(-1);
}

static void test_opt_o1_defer_pop_and_flags(void) {
    const char *src =
        "package main;\n"
        "__attribute__((noinline)) int sink8(int a, int b, int c, int d,\n"
        "                                    int e, int f, int g, int h) {\n"
        "    return a + b + c + d + e + f + g + h;\n"
        "}\n"
        "int two_stack_calls(int x) {\n"
        "    int r1 = sink8(x, 1, 2, 3, 4, 5, 6, 7);\n"
        "    int r2 = sink8(r1, 1, 2, 3, 4, 5, 6, 8);\n"
        "    return r2;\n"
        "}\n";

    /* Isolate -fdefer-pop from -fcombine-stack-adjustments. */
    X64FnStats on, off;
    opt_set_defer_pop(1);
    inspect_x64_fn_stats(src, "two_stack_calls", 1, 0, -1, -1, &on);
    opt_set_defer_pop(0);
    inspect_x64_fn_stats(src, "two_stack_calls", 1, 0, -1, -1, &off);
    opt_set_defer_pop(-1);
    T_ASSERT(on.n_sp_adj < off.n_sp_adj);
}

static void test_opt_o1_split_ivs_in_unroller_and_flags(void) {
    const char *src =
        "package main;\n"
        "int sum_arr(const int *a, int n) {\n"
        "    int s = 0;\n"
        "    for (int i = 0; i < n; i++) {\n"
        "        s += a[i] ^ i;\n"
        "    }\n"
        "    return s;\n"
        "}\n";

    int direct_on = 0, direct_off = 0;
    for (int mode = 0; mode < 2; mode++) {
        opt_set_split_ivs_in_unroller(mode == 0 ? 1 : 0);
        TranslationUnit tu;
        TokenArray tokens;
        IRModule *ir = ipap_compile_module(src, 2, -1, &tu, &tokens);
        const IRFunction *fn = find_ir_fn(ir, "sum_arr");
        T_ASSERT(fn != NULL);
        int seen2 = 0, seen3 = 0, seen4 = 0;
        for (size_t i = 0; i < fn->insts.len; i++) {
            const IRInst *in = &fn->insts.data[i];
            if (in->op == IR_CONST) {
                if (in->imm == 2) seen2 = 1;
                if (in->imm == 3) seen3 = 1;
                if (in->imm == 4) seen4 = 1;
            }
        }
        int cnt = seen2 + seen3 + seen4;
        if (mode == 0) direct_on = cnt;
        else direct_off = cnt;
        ir_module_free(ir); free(ir); tu_free(&tu); token_array_free(&tokens);
    }
    opt_set_split_ivs_in_unroller(-1);
    T_ASSERT(direct_on >= 2);
    T_ASSERT(direct_on >= direct_off);
}

static void test_opt_o1_schedule_fusion_x64_and_arm64(void) {
    const char *src_pair =
        "package main;\n"
        "long load_pair64(const long *p) {\n"
        "    long a = p[0];\n"
        "    long b = p[1];\n"
        "    return a + b;\n"
        "}\n"
        "void store_pair64(long *p, long a, long b) {\n"
        "    p[0] = a;\n"
        "    p[1] = b;\n"
        "}\n"
        "long vol_pair64(const volatile long *p) {\n"
        "    long a = p[0];\n"
        "    long b = p[1];\n"
        "    return a + b;\n"
        "}\n";

    /* ARM64: -fschedule-fusion fuses adjacent ldr/str into ldp/stp, shrinking word count. */
    A64FnStats lon, loff, son, soff, von, voff;
    opt_set_schedule_fusion(1);
    inspect_arm64_fn_stats(src_pair, "load_pair64", 1, -1, -1, -1, &lon);
    inspect_arm64_fn_stats(src_pair, "store_pair64", 1, -1, -1, -1, &son);
    inspect_arm64_fn_stats(src_pair, "vol_pair64", 1, -1, -1, -1, &von);
    opt_set_schedule_fusion(0);
    inspect_arm64_fn_stats(src_pair, "load_pair64", 1, -1, -1, -1, &loff);
    inspect_arm64_fn_stats(src_pair, "store_pair64", 1, -1, -1, -1, &soff);
    inspect_arm64_fn_stats(src_pair, "vol_pair64", 1, -1, -1, -1, &voff);
    opt_set_schedule_fusion(-1);
    T_ASSERT(lon.n_words < loff.n_words);
    T_ASSERT(son.n_words < soff.n_words);
    /* Volatile negative: must NOT fuse/shrink. */
    T_ASSERT_EQ_INT(von.n_words, voff.n_words);

    /* x86-64: macro-op fusion preserves exact size & compiles cleanly on cmp+jcc. */
    const char *src_x64 =
        "package main;\n"
        "__attribute__((noinline)) int sink8(int a, int b, int c, int d,\n"
        "                                    int e, int f, int g, int h) {\n"
        "    return a + b + c + d + e + f + g + h;\n"
        "}\n"
        "int cmp_branch(int x, int y) {\n"
        "    int r = sink8(x, y, 1, 2, 3, 4, 5, 6);\n"
        "    if (r > 10) return r + 1;\n"
        "    return r - 1;\n"
        "}\n";
    X64FnStats xon, xoff;
    opt_set_schedule_fusion(1);
    inspect_x64_fn_stats(src_x64, "cmp_branch", 1, -1, -1, -1, &xon);
    opt_set_schedule_fusion(0);
    inspect_x64_fn_stats(src_x64, "cmp_branch", 1, -1, -1, -1, &xoff);
    opt_set_schedule_fusion(-1);
    T_ASSERT_EQ_INT(xon.n_bytes, xoff.n_bytes);
}

static void test_opt_o1_pass_flags_table_and_behavior(void) {
    /* 1. Verify every table-driven pass flag:
     *    - default off at -O0, default on at -O1
     *    - -fno-<name> forces off even at -O1
     *    - -f<name> forces on even at -O0
     *    - reset (-1) restores default */
    for (int i = 0; i < OPT_PF_COUNT; i++) {
        OptPassFlag f = (OptPassFlag)i;
        const char *name = opt_pass_flag_name(f);
        T_ASSERT(name != NULL && name[0] != '\0');

        opt_set_pass_flag(f, -1);
        opt_set_level(0);
        T_ASSERT_EQ_INT(opt_pass_flag_enabled(f), 0);
        opt_set_level(1);
        T_ASSERT_EQ_INT(opt_pass_flag_enabled(f), 1);

        char buf[96];
        snprintf(buf, sizeof(buf), "-fno-%s", name);
        T_ASSERT_EQ_INT(opt_parse_pass_flag(buf), 1);
        opt_set_level(1);
        T_ASSERT_EQ_INT(opt_pass_flag_enabled(f), 0);

        snprintf(buf, sizeof(buf), "-f%s", name);
        T_ASSERT_EQ_INT(opt_parse_pass_flag(buf), 1);
        opt_set_level(0);
        T_ASSERT_EQ_INT(opt_pass_flag_enabled(f), 1);

        opt_set_pass_flag(f, -1);
    }
    T_ASSERT_EQ_INT(opt_parse_pass_flag("-fnonexistent-gcc-pass-xyz"), 0);
    T_ASSERT_EQ_INT(opt_parse_pass_flag("-fno-nonexistent-gcc-pass-xyz"), 0);
    T_ASSERT_EQ_INT(opt_parse_pass_flag("-O1"), 0);

    /* 2. Behavioral contrast: -fno-tree-sra vs -ftree-sra */
    {
        const char *src =
            "package main;\n"
            "struct Pair { int a; int b; };\n"
            "int use_pair(int n, int y) {\n"
            "    struct Pair p;\n"
            "    p.a = 0;\n"
            "    p.b = y;\n"
            "    for (int i = 0; i < n; i++) p.a += p.b + i;\n"
            "    return p.a + p.b;\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_TREE_SRA, -1);
        int alloc_on = count_ir_ops_simple(src, 1, "use_pair", IR_ALLOCA, NULL);
        opt_set_pass_flag(OPT_PF_TREE_SRA, 0);
        int alloc_off = count_ir_ops_simple(src, 1, "use_pair", IR_ALLOCA, NULL);
        opt_set_pass_flag(OPT_PF_TREE_SRA, -1);
        T_ASSERT_EQ_INT(alloc_on, 0);
        T_ASSERT(alloc_off >= 1);
    }

    /* 3. Behavioral contrast: -fno-tree-fre vs -ftree-fre */
    {
        const char *src =
            "package main;\n"
            "int dup_load(int *p) {\n"
            "    int a = *p;\n"
            "    int b = *p;\n"
            "    return a + b;\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_TREE_FRE, -1);
        int loads_on = count_ir_ops_simple(src, 1, "dup_load", IR_LOAD_PTR, NULL);
        opt_set_pass_flag(OPT_PF_TREE_FRE, 0);
        int loads_off = count_ir_ops_simple(src, 1, "dup_load", IR_LOAD_PTR, NULL);
        opt_set_pass_flag(OPT_PF_TREE_FRE, -1);
        T_ASSERT_EQ_INT(loads_on, 1);
        T_ASSERT(loads_off >= 2);
    }

    /* 4. Behavioral contrast: -fno-jump-tables vs -fjump-tables */
    {
        const char *src =
            "package main;\n"
            "int sw8(int x) {\n"
            "    switch (x) {\n"
            "    case 0: return 11;\n"
            "    case 1: return 22;\n"
            "    case 2: return 33;\n"
            "    case 3: return 44;\n"
            "    case 4: return 55;\n"
            "    case 5: return 66;\n"
            "    case 6: return 77;\n"
            "    case 7: return 88;\n"
            "    default: return -1;\n"
            "    }\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_JUMP_TABLES, -1);
        int jt_on = count_ir_ops_simple(src, 1, "sw8", IR_BR_TABLE, NULL);
        opt_set_pass_flag(OPT_PF_JUMP_TABLES, 0);
        int jt_off = count_ir_ops_simple(src, 1, "sw8", IR_BR_TABLE, NULL);
        opt_set_pass_flag(OPT_PF_JUMP_TABLES, -1);
        T_ASSERT(jt_on >= 1);
        T_ASSERT_EQ_INT(jt_off, 0);
    }

    /* 5. Behavioral contrast: -fno-peephole vs -fpeephole */
    {
        const char *src =
            "package main;\n"
            "int mul1(int x) { return x * 1; }\n";
        opt_set_pass_flag(OPT_PF_PEEPHOLE, -1);
        int mul_on = count_ir_ops_simple(src, 1, "mul1", IR_MUL, NULL);
        opt_set_pass_flag(OPT_PF_PEEPHOLE, 0);
        int mul_off = count_ir_ops_simple(src, 1, "mul1", IR_MUL, NULL);
        opt_set_pass_flag(OPT_PF_PEEPHOLE, -1);
        T_ASSERT_EQ_INT(mul_on, 0);
        T_ASSERT(mul_off >= 1);
    }

    /* 6. Behavioral contrast: -fno-if-conversion vs -fif-conversion */
    {
        const char *src =
            "package main;\n"
            "int cond_add(int c, int a, int b) {\n"
            "    int r = b;\n"
            "    if (c) r = a + 7;\n"
            "    return r;\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_SSA_PHIOPT, 0);
        opt_set_pass_flag(OPT_PF_IF_CONVERSION, -1);
        int sel_on = count_ir_ops_simple(src, 1, "cond_add", IR_SELECT, NULL);
        opt_set_pass_flag(OPT_PF_IF_CONVERSION, 0);
        int sel_off = count_ir_ops_simple(src, 1, "cond_add", IR_SELECT, NULL);
        opt_set_pass_flag(OPT_PF_IF_CONVERSION, -1);
        opt_set_pass_flag(OPT_PF_SSA_PHIOPT, -1);
        T_ASSERT(sel_on >= 1);
        T_ASSERT_EQ_INT(sel_off, 0);
    }

    /* 7. Behavioral contrast: -fno-early-inlining vs -fearly-inlining */
    {
        const char *src =
            "package main;\n"
            "static int tiny_add(int a, int b) { return a + b + 3; }\n"
            "int caller2(int x, int y) {\n"
            "    return tiny_add(x, y) + tiny_add(y, x);\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_EARLY_INLINING, -1);
        int calls_on = count_ir_ops_simple(src, 1, "caller2", IR_CALL, "tiny_add");
        opt_set_pass_flag(OPT_PF_EARLY_INLINING, 0);
        int calls_off = count_ir_ops_simple(src, 1, "caller2", IR_CALL, "tiny_add");
        opt_set_pass_flag(OPT_PF_EARLY_INLINING, -1);
        T_ASSERT_EQ_INT(calls_on, 0);
        T_ASSERT_EQ_INT(calls_off, 2);
    }

    /* 8. Behavioral contrast: -fno-guess-branch-probability vs default */
    {
        const char *src =
            "package main;\n"
            "int sum_n(int n) {\n"
            "    int s = 0;\n"
            "    for (int i = 0; i < n; i++) s += i;\n"
            "    return s;\n"
            "}\n";
        TokenArray tokens;
        token_array_init(&tokens);
        T_ASSERT_EQ_INT(lex(src, "<opt_guess_bp>", &tokens), FAKECC_OK);
        TranslationUnit tu;
        tu_init(&tu);
        T_ASSERT_EQ_INT(parse(&tokens, &tu), FAKECC_OK);
        T_ASSERT_EQ_INT(sema_check(&tu, 0), FAKECC_OK);
        IRModule ir;
        ir_module_init(&ir);
        T_ASSERT_EQ_INT(ir_generate(&tu, &ir, 0), FAKECC_OK);
        CFG cfg;
        cfg_build(&cfg, &ir.functions.data[0].insts);

        opt_set_level(1);
        opt_set_pass_flag(OPT_PF_GUESS_BRANCH_PROBABILITY, -1);
        BranchProfile bp_on;
        branch_profile_compute(&bp_on, &cfg, &ir.functions.data[0]);
        int skewed_on = 0;
        for (size_t b = 0; b < cfg.num; b++) {
            if (cfg.blocks[b].num_succs == 2 &&
                branch_profile_edge_prob(&bp_on, b, 0) != BR_PROB_BASE / 2)
                skewed_on = 1;
        }
        branch_profile_free(&bp_on);

        opt_set_pass_flag(OPT_PF_GUESS_BRANCH_PROBABILITY, 0);
        BranchProfile bp_off;
        branch_profile_compute(&bp_off, &cfg, &ir.functions.data[0]);
        int skewed_off = 0;
        for (size_t b = 0; b < cfg.num; b++) {
            if (cfg.blocks[b].num_succs == 2 &&
                branch_profile_edge_prob(&bp_off, b, 0) != BR_PROB_BASE / 2)
                skewed_off = 1;
        }
        branch_profile_free(&bp_off);
        opt_set_pass_flag(OPT_PF_GUESS_BRANCH_PROBABILITY, -1);

        cfg_free(&cfg);
        ir_module_free(&ir);
        tu_free(&tu);
        token_array_free(&tokens);
        T_ASSERT_EQ_INT(skewed_on, 1);
        T_ASSERT_EQ_INT(skewed_off, 0);
    }

    /* 9. Behavioral contrast: -fno-tree-loop-im / -fno-move-loop-invariants */
    {
#if defined(__x86_64__) && defined(__linux__)
        const char *run_src =
            "package main;\n"
            "int hoist_mul(int *a, int n, int x, int y) {\n"
            "    int s = 0;\n"
            "    for (int i = 0; i < n; i++) s += a[i] + x * y;\n"
            "    return s;\n"
            "}\n"
            "int main(void) {\n"
            "    int a[4] = {1, 2, 3, 4};\n"
            "    return hoist_mul(a, 4, 3, 5) == 70 ? 0 : 1;\n"
            "}\n";
        opt_set_pass_flag(OPT_PF_TREE_LOOP_IM, 0);
        T_ASSERT_EQ_INT(compile_and_run_bcdce(run_src, 1), 0);
        opt_set_pass_flag(OPT_PF_TREE_LOOP_IM, -1);
        opt_set_pass_flag(OPT_PF_MOVE_LOOP_INVARIANTS, 0);
        T_ASSERT_EQ_INT(compile_and_run_bcdce(run_src, 1), 0);
        opt_set_pass_flag(OPT_PF_MOVE_LOOP_INVARIANTS, -1);
#endif
    }
}


int main(void) {
    test_opt_reduces_alloca();
    test_opt_folds_return();
    test_opt_eliminates_dead();
    test_opt_idempotent();
    test_opt_no_allocas();
    test_opt_o1_gvn_cse();
    test_opt_o1_licm();
    test_opt_o1_if_convert();
    test_opt_o1_reassoc_add();
    test_opt_o1_sroa_bitcast();
    test_opt_o1_inline_static();
    test_opt_o1_select_fold();
    test_opt_o1_if_convert_diamond_same_val();
    test_opt_o1_scev_const_acc();
    test_opt_o1_scev_var_tri();
    test_opt_o1_scev_unsafe_le_umax();
    test_opt_o1_scev_preserve_side_effect();
    test_opt_o1_scev_multi_exit();
    test_opt_o1_scev_nondom_exit();
    test_opt_o1_preserve_loop_backedge_copy();
    test_opt_o1_tree_ch_compound_and();
    test_opt_o1_tree_ch_compound_or();
    test_opt_o1_tree_ch_multi_latch();
    test_opt_o1_tree_ch_enables_licm_load();
    test_opt_o1_tree_ch_skip_dowhile();
    test_opt_o1_tree_ch_skip_budget_and_forbidden();
    test_opt_o1_auto_inc_dec_arm64();
    test_opt_o1_ivopts_scale_step_dst_use();
    test_opt_o1_iv_to_pointer_hoisted_gaddr();
    test_opt_o1_printf_return_value_exact();
    test_opt_o1_printf_return_value_snprintf_zero_and_trunc();
    test_opt_o1_printf_return_value_range();
    test_opt_o1_printf_return_value_conservative_and_flags();
    test_opt_o1_stdarg_no_va_start();
    test_opt_o1_stdarg_gp_and_fp_bounds();
    test_opt_o1_stdarg_escape_va_copy_and_flags();
    test_opt_o1_branch_count_reg_basic();
    test_opt_o1_branch_count_reg_64bit_and_down();
    test_opt_o1_branch_count_reg_safety_and_flags();
    test_opt_o1_bit_tests_single_target();
    test_opt_o1_bit_tests_multi_target_and_flags();
    test_opt_o1_ira_share_spill_slots_disjoint();
    test_opt_o1_ira_share_spill_slots_overlap_and_loop();
    test_opt_o1_finline_extern_inline();
    test_opt_o1_finline_always_inline();
    test_opt_o1_finline_noinline();
    test_opt_o1_finline_fnptr();
    test_opt_o1_builtin_call_dce_library();
    test_opt_o1_builtin_call_dce_errno_and_attrs();
    test_opt_o1_builtin_call_dce_same_tu();
    test_opt_o1_ipa_modref_param_noalias_fre_licm();
    test_opt_o1_ipa_modref_struct_field_offsets();
    test_opt_o1_ipa_modref_global_dse();
    test_opt_o1_ipa_modref_alias_negative();
    test_opt_o1_ipa_profile_cold_chain();
    test_opt_o1_ipa_profile_no_inline_cold();
    test_opt_o1_ipa_profile_not_cold_cases();
    test_opt_o1_shrink_wrap_multi_early_chain();
    test_opt_o1_shrink_wrap_loop_hoist();
    test_opt_o1_shrink_wrap_arm64();
    test_opt_o1_compare_elim_arm64();
    test_opt_o1_cprop_registers_arm64();
    test_opt_o1_omit_frame_pointer_arm64();
    test_opt_o1_combine_stack_adjustments();
    test_opt_o1_post_ra_dse();
    test_opt_o1_if_conversion2();
    test_opt_o1_loop_im_global_and_tls_promote();
    test_opt_o1_loop_im_modref_alias_volatile_atomic();
    test_opt_o1_loop_im_cond_store_and_multiexit();
    test_opt_o1_fold_mem_offsets();
    test_opt_o1_split_wide_types();
    test_opt_o1_ira_hoist_pressure();
    test_opt_o1_ira_share_save_slots();
    test_opt_o1_shrink_wrap_separate_x64();
    test_opt_o1_shrink_wrap_separate_arm64();
    test_opt_o1_shrink_wrap_separate_empty_frame_no_redzone();
    test_opt_o1_alu_cbr_spilled_add_survives_call();
    test_opt_o1_aggressive_loop_optimizations_flags_and_safety();
    test_opt_o1_ivopts_affine_ptr_and_sharing();
    test_opt_o1_ivopts_widen_and_arm64();
    test_opt_o1_ivopts_store_iv_value_not_killed();
    test_opt_o1_ipa_pure_const_callgraph_cse_dce();
    test_opt_o1_ipa_pure_const_nested_licm_and_attrs();
    test_opt_o1_ipa_modref_store_fwd_and_ptr_inc();
    test_opt_o1_ipa_reference_and_addressable_toggles();
    test_opt_o1_ipa_modref_indirect_and_extern_negative();
    test_opt_o1_malloc_dce_and_allocation_dce();
    test_opt_o1_malloc_dce_same_tu_redef();
    test_opt_o1_lifetime_dse_alloca_free_and_memset();
    test_opt_o1_ipa_strict_aliasing_tbaa_and_negatives();
    test_opt_o1_ipa_stack_alignment_callgraph_and_negatives();
    test_opt_o1_inline_atomics_and_no_inline_fallback();
    test_opt_o1_function_cse_gvn_and_licm();
    test_opt_o1_gcse_lm_global_forward_diamond_loop_and_negatives();
    test_opt_o1_reorder_blocks_trace_and_flags();
    test_opt_o1_toplevel_reorder_hot_cold_and_flags();
    test_opt_o1_defer_pop_and_flags();
    test_opt_o1_split_ivs_in_unroller_and_flags();
    test_opt_o1_schedule_fusion_x64_and_arm64();
    test_opt_o1_pass_flags_table_and_behavior();
    return t_finalize();
}
