#include "fakecc/opt.h"
#include "fakecc/common.h"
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

/* ---- main ---- */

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
    return t_finalize();
}
