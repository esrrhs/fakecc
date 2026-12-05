#define _POSIX_C_SOURCE 200809L

#include "fakecc/ast.h"
#include "fakecc/common.h"
#include "fakecc/lexer.h"
#include "fakecc/parser.h"
#include "fakecc/sema.h"
#include "fakecc/token.h"
#include "test_framework.h"

#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#else
#include <stdio.h>
#include "win_isolate.h"
#endif

/* ---- helper: lex + parse ---- */
static TranslationUnit lex_parse(const char *src) {
    fakecc_clear_error();
    TokenArray arr;
    token_array_init(&arr);
    lex(src, "test.c", &arr);

    TranslationUnit tu;
    tu_init(&tu);
    parse(&arr, &tu);

    token_array_free(&arr);
    return tu;
}

static TranslationUnit lex_parse_file(const char *src, const char *filename) {
    fakecc_clear_error();
    TokenArray arr;
    token_array_init(&arr);
    lex(src, filename, &arr);
    TranslationUnit tu;
    tu_init(&tu);
    parse(&arr, &tu);
    token_array_free(&arr);
    return tu;
}

/* Run lex+parse; return 1 if an error was recorded. */
static int lex_parse_errors(const char *src) {
    fakecc_clear_error();
    TokenArray arr;
    token_array_init(&arr);
    int rc = lex(src, "test.c", &arr);
    if (rc != FAKECC_OK || fakecc_had_error()) {
        token_array_free(&arr);
        return 1;
    }
    TranslationUnit tu;
    tu_init(&tu);
    rc = parse(&arr, &tu);
    token_array_free(&arr);
    int err = rc != FAKECC_OK || fakecc_had_error();
    if (!err) tu_free(&tu);
    return err;
}

/* ---- tests ---- */

static void test_valid_program(void) {
    TranslationUnit tu = lex_parse("package main; int main() { return 42; }");
    T_ASSERT_STR_EQ(tu.package.name, "main");
    T_ASSERT_EQ_INT((int)tu.functions.len, 1);
    T_ASSERT_STR_EQ(tu.functions.data[0].name, "main");
    /* body is now StmtArray; first stmt is ST_RETURN */
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.len, 1);
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.data[0].kind, (int)ST_RETURN);
    T_ASSERT(tu.functions.data[0].body.data[0].u.value != NULL);
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.data[0].u.value->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(tu.functions.data[0].body.data[0].u.value->u.int_val, 42);
    tu_free(&tu);
}

static void test_return_zero(void) {
    TranslationUnit tu = lex_parse("package main; int main() { return 0; }");
    T_ASSERT_EQ_INT(tu.functions.data[0].body.data[0].u.value->u.int_val, 0);
    tu_free(&tu);
}

static void test_return_255(void) {
    TranslationUnit tu = lex_parse("package main; int main() { return 255; }");
    T_ASSERT_EQ_INT(tu.functions.data[0].body.data[0].u.value->u.int_val, 255);
    tu_free(&tu);
}

static void test_different_package_name(void) {
    TranslationUnit tu = lex_parse("package foo; int main() { return 1; }");
    T_ASSERT_STR_EQ(tu.package.name, "foo");
    tu_free(&tu);
}

/* Error-path tests: die_at records an error and returns errcode (no longer
 * aborts the process).  Fork so a crash on a partial AST cannot take down
 * the suite; the child exits non-zero iff an error was reported. */

static void test_missing_package_dies(void) {
    int pid = fork();
    if (pid == 0)
        _exit(lex_parse_errors("int main() { return 0; }") ? 1 : 0);
    int status;
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

static void test_import_dies(void) {
    int pid = fork();
    if (pid == 0)
        _exit(lex_parse_errors("package main; import \"foo\"; int main() { return 0; }") ? 1 : 0);
    int status;
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

static void test_missing_semicolon_dies(void) {
    int pid = fork();
    if (pid == 0)
        _exit(lex_parse_errors("package main int main() { return 0; }") ? 1 : 0);
    int status;
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

static void test_return_without_int_dies(void) {
    /* A bare `return;` is syntactically valid (the parser accepts it and
     * produces ST_RETURN with value==NULL); sema rejects it for a non-void
     * function.  We verify the parser accepts it and sema then errors. */
    int pid = fork();
    if (pid == 0)
        _exit(lex_parse_errors("package main; int main() { return ; }") ? 1 : 0);
    int status;
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    pid = fork();
    if (pid == 0) {
        fakecc_clear_error();
        TokenArray arr;
        token_array_init(&arr);
        lex("package main; int main() { return ; }", "test.c", &arr);
        TranslationUnit tu;
        tu_init(&tu);
        parse(&arr, &tu);
        int rc = sema_check(&tu, 1);
        int err = rc != FAKECC_OK || fakecc_had_error() || sema_has_errors();
        _exit(err ? 1 : 0);
    }
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

/* ---- Slice 2: expression AST tests ---- */

static void test_add_expr(void) {
    /* return 1+2; → BOP_ADD(INT_LIT(1), INT_LIT(2)) */
    TranslationUnit tu = lex_parse("package main; int main() { return 1+2; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.op, (int)BOP_ADD);
    T_ASSERT_EQ_INT((int)e->u.bin.l->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(e->u.bin.l->u.int_val, 1);
    T_ASSERT_EQ_INT((int)e->u.bin.r->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(e->u.bin.r->u.int_val, 2);
    tu_free(&tu);
}

static void test_mul_priority(void) {
    /* return 1+2*3; → BOP_ADD(1, BOP_MUL(2, 3)) */
    TranslationUnit tu = lex_parse("package main; int main() { return 1+2*3; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.op, (int)BOP_ADD);
    T_ASSERT_EQ_INT((int)e->u.bin.r->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.r->u.bin.op, (int)BOP_MUL);
    tu_free(&tu);
}

static void test_paren_expr(void) {
    /* return (1+2)*3; → BOP_MUL(BOP_ADD(1,2), 3) */
    TranslationUnit tu = lex_parse("package main; int main() { return (1+2)*3; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.op, (int)BOP_MUL);
    T_ASSERT_EQ_INT((int)e->u.bin.l->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.l->u.bin.op, (int)BOP_ADD);
    tu_free(&tu);
}

static void test_left_assoc_sub(void) {
    /* return 1-2-3; → BOP_SUB(BOP_SUB(1,2), 3) */
    TranslationUnit tu = lex_parse("package main; int main() { return 1-2-3; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.op, (int)BOP_SUB);
    T_ASSERT_EQ_INT((int)e->u.bin.l->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.l->u.bin.op, (int)BOP_SUB);
    tu_free(&tu);
}

static void test_unary_neg(void) {
    /* return -5; → EX_UNARY(UOP_NEG, INT_LIT(5)) */
    TranslationUnit tu = lex_parse("package main; int main() { return -5; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_UNARY);
    T_ASSERT_EQ_INT((int)e->u.un.op, (int)UOP_NEG);
    T_ASSERT_EQ_INT((int)e->u.un.operand->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(e->u.un.operand->u.int_val, 5);
    tu_free(&tu);
}

static void test_unary_pos(void) {
    /* return +5; → EX_UNARY(UOP_POS, INT_LIT(5)) */
    TranslationUnit tu = lex_parse("package main; int main() { return +5; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_UNARY);
    T_ASSERT_EQ_INT((int)e->u.un.op, (int)UOP_POS);
    T_ASSERT_EQ_INT(e->u.un.operand->u.int_val, 5);
    tu_free(&tu);
}

/* ---- Slice 3: variables / assignment ---- */

static void test_decl_assign_var(void) {
    /* int x; x = 42; return x;
     * → ST_DECL(x, init=NULL); ST_EXPR(EX_ASSIGN(EX_VAR x, INT 42)); ST_RETURN(EX_VAR x) */
    TranslationUnit tu = lex_parse(
        "package main; int main() { int x; x = 42; return x; }");
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.len, 3);

    Stmt *s0 = &tu.functions.data[0].body.data[0];
    T_ASSERT_EQ_INT((int)s0->kind, (int)ST_DECL);
    T_ASSERT_STR_EQ(s0->u.decl.name, "x");
    T_ASSERT(s0->u.decl.init == NULL);

    Stmt *s1 = &tu.functions.data[0].body.data[1];
    T_ASSERT_EQ_INT((int)s1->kind, (int)ST_EXPR);
    T_ASSERT_EQ_INT((int)s1->u.expr->kind, (int)EX_ASSIGN);
    T_ASSERT_EQ_INT((int)s1->u.expr->u.assign.lvalue->kind, (int)EX_VAR);
    T_ASSERT_STR_EQ(s1->u.expr->u.assign.lvalue->u.var.name, "x");
    T_ASSERT_EQ_INT((int)s1->u.expr->u.assign.rvalue->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(s1->u.expr->u.assign.rvalue->u.int_val, 42);

    Stmt *s2 = &tu.functions.data[0].body.data[2];
    T_ASSERT_EQ_INT((int)s2->kind, (int)ST_RETURN);
    T_ASSERT_EQ_INT((int)s2->u.value->kind, (int)EX_VAR);
    T_ASSERT_STR_EQ(s2->u.value->u.var.name, "x");
    tu_free(&tu);
}

static void test_chained_assign_right_assoc(void) {
    /* return x = y = 1; → EX_ASSIGN(EX_VAR x, EX_ASSIGN(EX_VAR y, INT 1)) */
    TranslationUnit tu = lex_parse(
        "package main; int main() { return x = y = 1; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_ASSIGN);
    T_ASSERT_EQ_INT((int)e->u.assign.lvalue->kind, (int)EX_VAR);
    T_ASSERT_STR_EQ(e->u.assign.lvalue->u.var.name, "x");
    T_ASSERT_EQ_INT((int)e->u.assign.rvalue->kind, (int)EX_ASSIGN);
    T_ASSERT_EQ_INT((int)e->u.assign.rvalue->u.assign.lvalue->kind, (int)EX_VAR);
    T_ASSERT_STR_EQ(e->u.assign.rvalue->u.assign.lvalue->u.var.name, "y");
    T_ASSERT_EQ_INT((int)e->u.assign.rvalue->u.assign.rvalue->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(e->u.assign.rvalue->u.assign.rvalue->u.int_val, 1);
    tu_free(&tu);
}

static void test_var_in_binop(void) {
    /* return x + 1; → EX_BINOP(EX_VAR x, INT 1) */
    TranslationUnit tu = lex_parse(
        "package main; int main() { return x + 1; }");
    Expr *e = tu.functions.data[0].body.data[0].u.value;
    T_ASSERT_EQ_INT((int)e->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)e->u.bin.op, (int)BOP_ADD);
    T_ASSERT_EQ_INT((int)e->u.bin.l->kind, (int)EX_VAR);
    T_ASSERT_STR_EQ(e->u.bin.l->u.var.name, "x");
    T_ASSERT_EQ_INT((int)e->u.bin.r->kind, (int)EX_INT_LIT);
    T_ASSERT_EQ_INT(e->u.bin.r->u.int_val, 1);
    tu_free(&tu);
}

static void test_decl_with_init(void) {
    /* int x = 1 + 2; → ST_DECL with init->kind == EX_BINOP */
    TranslationUnit tu = lex_parse(
        "package main; int main() { int x = 1 + 2; return x; }");
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.len, 2);
    Stmt *s0 = &tu.functions.data[0].body.data[0];
    T_ASSERT_EQ_INT((int)s0->kind, (int)ST_DECL);
    T_ASSERT_STR_EQ(s0->u.decl.name, "x");
    T_ASSERT(s0->u.decl.init != NULL);
    T_ASSERT_EQ_INT((int)s0->u.decl.init->kind, (int)EX_BINOP);
    T_ASSERT_EQ_INT((int)s0->u.decl.init->u.bin.op, (int)BOP_ADD);
    tu_free(&tu);
}

static void test_nested_function(void) {
    /* Nested function definitions are not supported by FakeCC; the parser
     * rejects them with die_at() (records error + returns). */
    const char *src =
        "package main; int main() { int nested(int x) { return x * 2; } return nested(21); }";
#ifdef _WIN32
    char path[260];
    snprintf(path, sizeof path, "%s", win_tmp("fakecc_nested_err.txt"));
    int fd = _open(path, _O_WRONLY | _O_CREAT | _O_TRUNC, 0600);
    int saved = _dup(2);
    T_ASSERT(fd >= 0 && saved >= 0);
    _dup2(fd, 2);
    _close(fd);
    int err = lex_parse_errors(src);
    fflush(stderr);
    _dup2(saved, 2);
    _close(saved);
    FILE *f = fopen(path, "rb");
    T_ASSERT(f != NULL);
    char buf[4096];
    size_t total = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    remove(path);
    buf[total] = '\0';
    T_ASSERT(err);
    T_ASSERT(strstr(buf, "Nested functions are not supported") != NULL);
#else
    int p[2];
    T_ASSERT_EQ_INT(pipe(p), 0);
    pid_t pid = fork();
    T_ASSERT(pid >= 0);
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], 2);
        close(p[1]);
        int err = lex_parse_errors(src);
        _exit(err ? 1 : 0);
    }
    close(p[1]);
    char buf[4096];
    size_t total = 0;
    ssize_t n;
    while ((n = read(p[0], buf + total, sizeof(buf) - 1 - total)) > 0) {
        total += (size_t)n;
    }
    close(p[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    buf[total] = '\0';
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 1);  /* rejected */
    T_ASSERT(strstr(buf, "Nested functions are not supported") != NULL);
#endif
}

static void test_stmt_expr(void) {
    TranslationUnit tu = lex_parse(
        "package main; int main() { int x = ({ int a = 1; a + 2; }); return x; }");
    T_ASSERT_EQ_INT((int)tu.functions.len, 1);
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.len, 2);
    Stmt *s0 = &tu.functions.data[0].body.data[0];
    T_ASSERT_EQ_INT((int)s0->kind, (int)ST_DECL);
    T_ASSERT(s0->u.decl.init != NULL);
    T_ASSERT_EQ_INT((int)s0->u.decl.init->kind, (int)EX_STMT_EXPR);
    T_ASSERT(s0->u.decl.init->u.stmt_expr.stmts != NULL);
    T_ASSERT_EQ_INT((int)s0->u.decl.init->u.stmt_expr.stmts->len, 2);
    tu_free(&tu);
}

static void test_typeof_expr(void) {
    TranslationUnit tu = lex_parse(
        "package main; struct S { double val; }; "
        "int main() { "
        "  struct S s; "
        "  typeof(s.val) d = 3.14; "
        "  double arr[5]; "
        "  typeof(arr[0]) *p = &d; "
        "  typeof(1 + 2.0) res = *p + d; "
        "  return 0; "
        "}");
    T_ASSERT_EQ_INT((int)tu.functions.len, 1);
    T_ASSERT_EQ_INT((int)tu.functions.data[0].body.len, 6);
    /* Check s.val typeof produced double */
    Stmt *s1 = &tu.functions.data[0].body.data[1];
    T_ASSERT_EQ_INT((int)s1->kind, (int)ST_DECL);
    T_ASSERT_EQ_INT((int)s1->u.decl.type.kind, (int)TY_FLOAT);
    T_ASSERT_EQ_INT((int)s1->u.decl.type.width, 8);
    /* Check arr[0] typeof produced double* */
    Stmt *s3 = &tu.functions.data[0].body.data[3];
    T_ASSERT_EQ_INT((int)s3->kind, (int)ST_DECL);
    T_ASSERT_EQ_INT((int)s3->u.decl.type.kind, (int)TY_PTR);
    T_ASSERT_EQ_INT((int)s3->u.decl.type.pointee->kind, (int)TY_FLOAT);
    tu_free(&tu);
}

static int parse_dies(const char *src) {
    int pid = fork();
    if (pid == 0)
        _exit(lex_parse_errors(src) ? 1 : 0);
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) != 0;
}

static int parse_cpp_dies(const char *src) {
    int pid = fork();
    if (pid == 0) {
        fakecc_clear_error();
        TokenArray arr;
        token_array_init(&arr);
        int rc = lex(src, "test.cpp", &arr);
        TranslationUnit tu;
        tu_init(&tu);
        if (rc == FAKECC_OK) rc = parse(&arr, &tu);
        token_array_free(&arr);
        _exit(rc != FAKECC_OK || fakecc_had_error() ? 1 : 0);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) != 0;
}

static void test_parse_error_paths(void) {
    T_ASSERT(parse_dies("package main; struct S { int x; }; struct S { int y; }; int main() { return 0; }"));
    T_ASSERT(parse_dies("package main; union U { int x; }; union U { int y; }; int main() { return 0; }"));
    T_ASSERT(parse_dies("package main; int restrict x; int main() { return 0; }"));
    T_ASSERT(parse_dies("package main; int main() { return (1; }"));
    T_ASSERT(parse_dies("package main; int main() { return 1uu; }"));
    T_ASSERT(parse_dies("package main; int main() { struct S { int x; } s; s. = 1; return 0; }"));
    T_ASSERT(parse_dies("package main; int main() { &&1; return 0; }"));
    T_ASSERT(parse_dies("package main; int main() { int a = { . = 1 }; return 0; }"));
}

static void test_class_lowers_fields_and_methods(void) {
    TranslationUnit tu = lex_parse_file(
        "package main;\n"
        "class Counter {\n"
        "private: int value;\n"
        "public: int get() { return this->value; }\n"
        "        void set(int n) { this->value = n; return; }\n"
        "};\n"
        "int main() { Counter c; return c.get(); }\n",
        "test.cpp");
    const StructDef *sd = struct_registry_find_c(&tu.structs, "Counter");
    T_ASSERT(sd != NULL && sd->is_class);
    T_ASSERT_EQ_INT(sd->num_members, 1);
    T_ASSERT_EQ_INT(sd->members[0].is_private, 1);
    const Type *alias = typedef_registry_find(&tu.typedefs, "Counter");
    T_ASSERT(alias != NULL && alias->kind == TY_STRUCT);
    T_ASSERT_EQ_INT((int)tu.functions.len, 3);
    T_ASSERT_STR_EQ(tu.functions.data[0].name, "Counter__get");
    T_ASSERT_STR_EQ(tu.functions.data[0].params.data[0].name, "this");
    T_ASSERT_EQ_INT((int)tu.functions.data[0].params.data[0].type.kind,
                    (int)TY_PTR);
    T_ASSERT_STR_EQ(tu.functions.data[1].name, "Counter__set");
    T_ASSERT_EQ_INT((int)tu.functions.data[1].params.len, 2);
    tu_free(&tu);
}

static void test_unsupported_class_features_die(void) {
    T_ASSERT(parse_cpp_dies(
        "package main; class B {}; class D : public B {}; int main(){return 0;}"));
    T_ASSERT(parse_cpp_dies(
        "package main; class C { public: C() { return; } }; int main(){return 0;}"));
    T_ASSERT(parse_cpp_dies(
        "package main; class C { public: ~C() { return; } }; int main(){return 0;}"));
    T_ASSERT(parse_cpp_dies(
        "package main; class C { public: int operator+(C c) { return 0; } }; int main(){return 0;}"));
    T_ASSERT(parse_cpp_dies(
        "package main; class C { public: virtual int f() { return 0; } }; int main(){return 0;}"));
    T_ASSERT(parse_cpp_dies(
        "package main; template<class T> class C {}; int main(){return 0;}"));
}

static void test_interface_lowers_pure_methods(void) {
    TranslationUnit tu = lex_parse_file(
        "package main; class Accumulator { public: virtual int add(int n) = 0; };"
        "int main() { return 0; }",
        "test.cpp");
    const StructDef *sd = struct_registry_find_c(&tu.structs, "Accumulator");
    T_ASSERT(sd != NULL && sd->is_interface);
    T_ASSERT_STR_EQ(tu.functions.data[0].name, "Accumulator__add");
    T_ASSERT(tu.functions.data[0].is_extern);
    T_ASSERT_EQ_INT((int)tu.functions.data[0].params.len, 2);
    tu_free(&tu);
}

static void test_wide_string_escapes(void) {
    TranslationUnit tu = lex_parse(
        "package main; int main() { void *p = L\"\\x41\\101\"; return 0; }");
    T_ASSERT_EQ_INT((int)tu.functions.len, 1);
    Stmt *s0 = &tu.functions.data[0].body.data[0];
    T_ASSERT_EQ_INT((int)s0->kind, (int)ST_DECL);
    T_ASSERT(s0->u.decl.init != NULL);
    T_ASSERT_EQ_INT((int)s0->u.decl.init->kind, (int)EX_COMPOUND_LITERAL);
    Expr *init_list = s0->u.decl.init->u.compound.init;
    T_ASSERT_EQ_INT((int)init_list->kind, (int)EX_INIT_LIST);
    T_ASSERT_EQ_INT(init_list->u.init_list.num_elements, 3); /* 'A', 'A', '\0' */
    T_ASSERT_EQ_INT(init_list->u.init_list.elements[0]->u.int_val, 0x41);
    T_ASSERT_EQ_INT(init_list->u.init_list.elements[1]->u.int_val, 0x41);
    T_ASSERT_EQ_INT(init_list->u.init_list.elements[2]->u.int_val, 0);
    tu_free(&tu);
}

static void test_packed_member_align(void) {
    TranslationUnit tu = lex_parse(
        "package main;\n"
        "struct __attribute__((packed)) S {\n"
        "    char c;\n"
        "    int x __attribute__((aligned(8)));\n"
        "    char d;\n"
        "};\n"
        "int main() { return 0; }\n"
    );
    const StructDef *sd = struct_registry_find_c(&tu.structs, "S");
    T_ASSERT(sd != NULL);
    T_ASSERT_EQ_INT((int)sd->size, 16);
    T_ASSERT_EQ_INT((int)sd->members[1].offset, 8);
    T_ASSERT_EQ_INT((int)sd->members[2].offset, 12);
    tu_free(&tu);
}

/* Regression: multiple declarators in one declaration used to shallow-copy
 * the Type into prepend, causing shared ownership of Type::pointee and a
 * heap-use-after-free on the second stmt_free.  Fixed by cloning the type. */
static void test_multi_declarator_no_uaf(void) {
    /* Simple case: two pointer declarators */
    TranslationUnit tu = lex_parse(
        "package main;\n"
        "int main() {\n"
        "    int *y, *z;\n"
        "    return 0;\n"
        "}\n"
    );
    tu_free(&tu);

    /* Multiple redeclarations (fuzzer crash input simplified) */
    TranslationUnit tu2 = lex_parse(
        "package main;\n"
        "int main() {\n"
        "    int *a;\n"
        "    int *a;\n"
        "    int *a;\n"
        "    return 0;\n"
        "}\n"
    );
    tu_free(&tu2);

    /* Three declarators */
    TranslationUnit tu3 = lex_parse(
        "package main;\n"
        "int main() {\n"
        "    int *a, *b, *c;\n"
        "    return 0;\n"
        "}\n"
    );
    tu_free(&tu3);
}

/* ---- main ---- */

int main(void) {
    test_multi_declarator_no_uaf();
    test_packed_member_align();
    test_valid_program();
    test_return_zero();
    test_return_255();
    test_different_package_name();
    test_missing_package_dies();
    test_import_dies();
    test_missing_semicolon_dies();
    test_return_without_int_dies();
    test_add_expr();
    test_mul_priority();
    test_paren_expr();
    test_left_assoc_sub();
    test_unary_neg();
    test_unary_pos();
    test_decl_assign_var();
    test_chained_assign_right_assoc();
    test_var_in_binop();
    test_decl_with_init();
    test_nested_function();
    test_stmt_expr();
    test_typeof_expr();
    test_wide_string_escapes();
    test_parse_error_paths();
    test_class_lowers_fields_and_methods();
    test_unsupported_class_features_die();
    test_interface_lowers_pure_methods();
    return t_finalize();
}
