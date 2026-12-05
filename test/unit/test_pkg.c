#define _POSIX_C_SOURCE 200809L
#include "fakecc/ast.h"
#include "fakecc/common.h"
#include "fakecc/lexer.h"
#include "fakecc/parser.h"
#include "fakecc/pkg.h"
#include "fakecc/sema.h"
#include "test_framework.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#else
#include "win_isolate.h"
#endif

static char *write_file(const char *dir, const char *name, const char *body) {
    size_t n = strlen(dir) + 1 + strlen(name) + 1;
    char *path = malloc(n);
    snprintf(path, n, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    T_ASSERT(f != NULL);
    fputs(body, f);
    fclose(f);
    return path;
}

static void test_load_and_export(void) {
#ifdef _WIN32
    char tmpl[260];
    const char *tmp = getenv("TEMP");
    snprintf(tmpl, sizeof tmpl, "%s\\fakecc_pkg_XXXXXX", tmp && tmp[0] ? tmp : ".");
#else
    char tmpl[] = "/tmp/fakecc_pkg_XXXXXX";
#endif
    char *root = mkdtemp(tmpl);
    T_ASSERT(root != NULL);

    char pkgdir[256];
    snprintf(pkgdir, sizeof pkgdir, "%s/util", root);
    T_ASSERT(mkdir(pkgdir, 0755) == 0);

    char *p1 = write_file(pkgdir, "a.c",
        "package util;\n"
        "int add(int x, int y) { return x + y; }\n"
        "static int hidden(void) { return 0; }\n");
    char *p2 = write_file(pkgdir, "b.c",
        "package util;\n"
        "int add(int x, int y);\n"
        "int double_it(int x) { return add(x, x); }\n");

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, root);

    SourceLoc loc = {0};
    Package *pkg = pkg_load(&ctx, "util", loc);
    T_ASSERT(pkg != NULL);
    T_ASSERT(strcmp(pkg->name, "util") == 0);
    T_ASSERT(pkg->nfiles == 2);
    T_ASSERT(pkg_find_func(pkg, "add") != NULL);
    T_ASSERT(pkg_find_func(pkg, "double_it") != NULL);
    T_ASSERT(pkg_find_func(pkg, "hidden") == NULL); /* static */
    T_ASSERT(pkg_load(&ctx, "util", loc) == pkg); /* cache hit */

    pkg_ctx_free(&ctx);
    free(p1);
    free(p2);
}

static void test_cycle_detected(void) {
#ifdef _WIN32
    char tmpl[260];
    const char *tmp = getenv("TEMP");
    snprintf(tmpl, sizeof tmpl, "%s\\fakecc_pkg_XXXXXX", tmp && tmp[0] ? tmp : ".");
#else
    char tmpl[] = "/tmp/fakecc_pkg_XXXXXX";
#endif
    char *root = mkdtemp(tmpl);
    T_ASSERT(root != NULL);

    char pa[256], pb[256];
    snprintf(pa, sizeof pa, "%s/pa", root);
    snprintf(pb, sizeof pb, "%s/pb", root);
    T_ASSERT(mkdir(pa, 0755) == 0);
    T_ASSERT(mkdir(pb, 0755) == 0);
    free(write_file(pa, "a.c",
                    "package pa;\nimport pb;\nint a(void) { return 0; }\n"));
    free(write_file(pb, "b.c",
                    "package pb;\nimport pa;\nint b(void) { return 0; }\n"));

    int pid = fork();
    if (pid == 0) {
        fakecc_clear_error();
        PkgContext ctx;
        pkg_ctx_init(&ctx);
        pkg_ctx_add_path(&ctx, root);
        SourceLoc loc = {0};
        Package *pkg = pkg_load(&ctx, "pa", loc); /* should error on cycle */
        int err = pkg == NULL || fakecc_had_error();
        _exit(err ? 1 : 0);
    }
    int status;
    waitpid(pid, &status, 0);
    T_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) != 0);
}

static int child_dies(void (*fn)(void)) {
    int pid = fork();
    if (pid == 0) {
        int nulfd = open("/dev/null", O_WRONLY);
        if (nulfd >= 0) {
            dup2(nulfd, STDERR_FILENO);
            close(nulfd);
        }
        fakecc_clear_error();
        fn();
        _exit(fakecc_had_error() ? 1 : 0);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) != 0;
}

static char g_root[256];
static const char *g_load_name;
static const char *g_src;
static const char *g_preload;

static void do_pkg_load(void) {
    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, g_root);
    SourceLoc loc = {0};
    pkg_load(&ctx, g_load_name, loc);
    pkg_ctx_free(&ctx);
}

static void do_parse_sema(void) {
    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, g_root);
    SourceLoc loc = {0};
    if (g_preload)
        pkg_load(&ctx, g_preload, loc);
    TokenArray arr;
    token_array_init(&arr);
    lex(g_src, "t.c", &arr);
    TranslationUnit tu;
    tu_init(&tu);
    parse_in_pkg(&arr, &tu, &ctx);
    token_array_free(&arr);
    sema_check_in_pkg(&tu, 1, &ctx);
    tu_free(&tu);
    pkg_ctx_free(&ctx);
}

static char *make_root(void) {
#ifdef _WIN32
    char tmpl[260];
    const char *tmp = getenv("TEMP");
    snprintf(tmpl, sizeof tmpl, "%s\\fakecc_pkg_XXXXXX", tmp && tmp[0] ? tmp : ".");
#else
    char tmpl[] = "/tmp/fakecc_pkg_XXXXXX";
#endif
    char *root = mkdtemp(tmpl);
    T_ASSERT(root != NULL);
    snprintf(g_root, sizeof g_root, "%s", root);
    return g_root;
}

static void mkdir_pkg(const char *root, const char *name) {
    char dir[256];
    snprintf(dir, sizeof dir, "%s/%s", root, name);
    T_ASSERT(mkdir(dir, 0755) == 0);
}

/* Create a nested path (Go-style import paths are multi-level). */
static void mkdir_nested(const char *root, const char *rel) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s/%s", root, rel);
    size_t start = strlen(root) + 1;
    for (size_t i = start; buf[i]; i++) {
        if (buf[i] == '/') {
            buf[i] = '\0';
            mkdir(buf, 0755);
            buf[i] = '/';
        }
    }
    mkdir(buf, 0755);
}

static void test_pkg_die_at(void) {
    char *root = make_root();
    mkdir_pkg(root, "empty");
    g_load_name = "empty";
    T_ASSERT(child_dies(do_pkg_load)); /* no .c files → package not found */

    g_load_name = "missing";
    T_ASSERT(child_dies(do_pkg_load));

    mkdir_pkg(root, "wrong");
    free(write_file(root, "wrong/a.c", "package other;\nint x;\n"));
    g_load_name = "wrong";
    T_ASSERT(child_dies(do_pkg_load));

    mkdir_pkg(root, "util");
    free(write_file(root, "util/a.c",
                    "package util;\n"
                    "int add(int x, int y) { return x + y; }\n"));
    mkdir_pkg(root, "shapes");
    free(write_file(root, "shapes/s.c",
                    "package shapes;\n"
                    "typedef struct S { int x; int y; } T;\n"));

    g_preload = NULL;
    g_src = "package main; import util; import util; int main(){return 0;}";
    T_ASSERT(child_dies(do_parse_sema));

    g_src = "package main; import util; util.NoSuch x; int main(){return 0;}";
    T_ASSERT(child_dies(do_parse_sema));

    g_src = "package main; import util; int main() { return util.nope; }";
    T_ASSERT(child_dies(do_parse_sema));

    g_src = "package main; import util; int main() { return add(1, 2); }";
    T_ASSERT(child_dies(do_parse_sema));

    g_preload = "util";
    g_src = "package main; int main() { return add(1, 2); }";
    T_ASSERT(child_dies(do_parse_sema));

    g_preload = NULL;
    g_src = "package main; import shapes; struct S { int x; }; shapes.T v; "
            "int main(){return 0;}";
    T_ASSERT(child_dies(do_parse_sema));
}

static void test_pkg_typedef_enum(void) {
#ifdef _WIN32
    char tmpl[260];
    const char *tmp = getenv("TEMP");
    snprintf(tmpl, sizeof tmpl, "%s\\fakecc_pkg_XXXXXX", tmp && tmp[0] ? tmp : ".");
#else
    char tmpl[] = "/tmp/fakecc_pkg_XXXXXX";
#endif
    char *root = mkdtemp(tmpl);
    T_ASSERT(root != NULL);

    char pkgdir[256];
    snprintf(pkgdir, sizeof pkgdir, "%s/util", root);
    T_ASSERT(mkdir(pkgdir, 0755) == 0);

    char *p1 = write_file(pkgdir, "a.c",
        "package util;\n"
        "struct Node { int v; };\n"
        "typedef struct Node NodeT;\n"
        "typedef struct Node *NodeP;\n"
        "enum Color { RED = 1, BLUE = 2 };\n");
    char *p2 = write_file(pkgdir, "z.c",
        "package util;\n"
        "NodeP gp;\n"
        "NodeT gt;\n"
        "int n = RED;\n");

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, root);

    SourceLoc loc = {0};
    Package *pkg = pkg_load(&ctx, "util", loc);
    T_ASSERT(pkg != NULL);
    T_ASSERT(pkg_find_enum(pkg, "Color") != NULL);
    T_ASSERT(pkg_find_typedef(pkg, "NodeT") != NULL);
    T_ASSERT(pkg_find_typedef(pkg, "NodeP") != NULL);

    TranslationUnit tu;
    tu_init(&tu);
    typedef_registry_add(&tu.typedefs, "NodeT", type_make_int(4, 0));
    pkg_import_typedef(&tu, "NodeT", pkg_find_typedef(pkg, "NodeT"), pkg);
    pkg_import_typedef(&tu, "NodeP", pkg_find_typedef(pkg, "NodeP"), pkg);
    T_ASSERT(typedef_registry_find(&tu.typedefs, "NodeP") != NULL);
    tu_free(&tu);

    pkg_ctx_free(&ctx);
    free(p1);
    free(p2);
}

/* Go-style import paths: nested directories, package clause as the name,
 * and explicit aliases. */
static void test_go_style_imports(void) {
    char *root = make_root();
    mkdir_nested(root, "example.com/team/math");
    mkdir_nested(root, "example.com/team/adddir");

    char mathdir[256], adddir[256];
    snprintf(mathdir, sizeof mathdir, "%s/example.com/team/math", root);
    snprintf(adddir, sizeof adddir, "%s/example.com/team/adddir", root);
    free(write_file(mathdir, "math.c",
        "package math;\n"
        "int add(int a, int b) { return a + b; }\n"));
    free(write_file(adddir, "calc.c",
        "package calc;\n"
        "int twice(int x) { return x * 2; }\n"));

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, root);
    SourceLoc loc = {0};

    Package *m = pkg_load_spec(&ctx, "example.com/team/math", NULL, NULL, loc);
    T_ASSERT(m != NULL);
    T_ASSERT_STR_EQ(m->name, "math");
    T_ASSERT(m->path != NULL);
    T_ASSERT_STR_EQ(m->path, "example.com/team/math");
    T_ASSERT(pkg_find_func(m, "add") != NULL);
    T_ASSERT(pkg_find_path(&ctx, "example.com/team/math") == m);

    /* Go: the package clause, not the directory basename, is the name. */
    Package *c = pkg_load_spec(&ctx, "example.com/team/adddir", NULL, NULL, loc);
    T_ASSERT(c != NULL);
    T_ASSERT_STR_EQ(c->name, "calc");
    T_ASSERT(pkg_find(&ctx, "calc") == c);

    /* An explicit alias resolves through pkg_find() as well. */
    Package *a = pkg_load_spec(&ctx, "example.com/team/math", NULL, "m", loc);
    T_ASSERT(a == m); /* cache hit by import path */
    T_ASSERT(pkg_find(&ctx, "m") == m);

    pkg_ctx_free(&ctx);
}

/* Module cache, --offline, and fakecc.mod replace/require. */
static void test_module_cache_and_modfile(void) {
    char *root = make_root();
    char cache[256], modpath[256], lm[256];
    snprintf(cache, sizeof cache, "%s/cache", root);
    snprintf(modpath, sizeof modpath, "%s/fakecc.mod", root);
    snprintf(lm, sizeof lm, "%s/localmath", root);
    size_t v1n = strlen(cache) + sizeof("/github.com/acme/hello@v1.0") + 1;
    char *v1dir = malloc(v1n);
    T_ASSERT(v1dir != NULL);
    snprintf(v1dir, v1n, "%s/github.com/acme/hello@v1.0", cache);

    mkdir(cache, 0755);
    mkdir_nested(cache, "github.com/acme/hello@v1.0");
    free(write_file(v1dir, "hello.c",
        "package hello;\n"
        "int value(void) { return 7; }\n"));
    mkdir_nested(root, "localmath");
    free(write_file(lm, "math.c",
        "package math;\n"
        "int add(int a, int b) { return 99; }\n"));

    FILE *f = fopen(modpath, "w");
    T_ASSERT(f != NULL);
    fputs("module example.com/me/app\n"
          "replace example.com/team/math => localmath\n"
          "require github.com/acme/hello v1.0\n", f);
    fclose(f);

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_set_cache_dir(&ctx, cache);
    pkg_ctx_set_offline(&ctx, 1); /* never reach the network */
    T_ASSERT(pkg_ctx_load_modfile(&ctx, modpath) == 0);
    SourceLoc loc = {0};

    Package *r = pkg_load_spec(&ctx, "example.com/team/math", NULL, NULL, loc);
    T_ASSERT(r != NULL);
    T_ASSERT_STR_EQ(r->name, "math");
    T_ASSERT(pkg_find_func(r, "add") != NULL);

    /* require pins v1.0, so the cache key is hello@v1.0. */
    Package *h = pkg_load_spec(&ctx, "github.com/acme/hello", NULL, NULL, loc);
    T_ASSERT(h != NULL);
    T_ASSERT_STR_EQ(h->name, "hello");
    T_ASSERT(h->ref != NULL);
    T_ASSERT_STR_EQ(h->ref, "v1.0");
    T_ASSERT(pkg_find_func(h, "value") != NULL);

    pkg_ctx_free(&ctx);
    free(v1dir);
}

/* Minimal version selection: A wants C v1.2.0, B wants C v1.5.0, the main
 * module imports C without a ref.  The build list must contain exactly one
 * C, at v1.5.0, and the loaded Package must carry that version. */
static void test_mvs_picks_max(void) {
    char *root = make_root();
    mkdir_nested(root, "example.com/a");
    mkdir_nested(root, "example.com/b");
    mkdir_nested(root, "example.com/c@v1.2.0");
    mkdir_nested(root, "example.com/c@v1.5.0");
    char adir[256], bdir[256], c12[256], c15[256];
    snprintf(adir, sizeof adir, "%s/example.com/a", root);
    snprintf(bdir, sizeof bdir, "%s/example.com/b", root);
    snprintf(c12, sizeof c12, "%s/example.com/c@v1.2.0", root);
    snprintf(c15, sizeof c15, "%s/example.com/c@v1.5.0", root);

    free(write_file(adir, "a.c", "package a;\nint av(void) { return 1; }\n"));
    free(write_file(adir, "fakecc.mod",
                    "module example.com/a\nrequire example.com/c v1.2.0\n"));
    free(write_file(bdir, "b.c", "package b;\nint bv(void) { return 2; }\n"));
    free(write_file(bdir, "fakecc.mod",
                    "module example.com/b\nrequire example.com/c v1.5.0\n"));
    free(write_file(c12, "c.c", "package c;\nint cv(void) { return 12; }\n"));
    free(write_file(c15, "c.c", "package c;\nint cv(void) { return 15; }\n"));
    char *mainc = write_file(root, "mvs.c",
        "package main;\n"
        "import \"example.com/a\";\n"
        "import \"example.com/b\";\n"
        "import \"example.com/c\";\n"
        "int main(void) { return a.av() + b.bv() + c.cv(); }\n");

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, root);
    pkg_ctx_set_offline(&ctx, 1);
    const char *files[1];
    files[0] = mainc;
    T_ASSERT(pkg_ctx_resolve_modules(&ctx, files, 1) == FAKECC_OK);

    const PkgModule *mod = pkg_find_module(&ctx, "example.com/c");
    T_ASSERT(mod != NULL);
    T_ASSERT(mod->version != NULL);
    T_ASSERT_STR_EQ(mod->version, "v1.5.0");
    T_ASSERT(strstr(mod->dir, "c@v1.5.0") != NULL);

    SourceLoc loc = {0};
    Package *pc = pkg_load_spec(&ctx, "example.com/c", NULL, NULL, loc);
    T_ASSERT(pc != NULL);
    T_ASSERT(pc->ref != NULL);
    T_ASSERT_STR_EQ(pc->ref, "v1.5.0");
    T_ASSERT(pkg_find_func(pc, "cv") != NULL);

    /* Looking the same path up again at the selected version is a hit; a
     * different version is never silently reused. */
    T_ASSERT(pkg_find_path_ver(&ctx, "example.com/c", "v1.5.0") == pc);
    T_ASSERT(pkg_find_path_ver(&ctx, "example.com/c", "v1.2.0") == NULL);

    free(mainc);
    pkg_ctx_free(&ctx);
}

/* An unversioned import of a dependency's dependency resolves to the
 * version the graph selected, not to HEAD. */
static void test_transitive_requirement(void) {
    char *root = make_root();
    mkdir_nested(root, "example.com/a");
    mkdir_nested(root, "example.com/c@v1.0.0");
    char adir[256], cdir[256];
    snprintf(adir, sizeof adir, "%s/example.com/a", root);
    snprintf(cdir, sizeof cdir, "%s/example.com/c@v1.0.0", root);
    free(write_file(adir, "a.c", "package a;\nint av(void) { return 1; }\n"));
    free(write_file(adir, "fakecc.mod",
                    "module example.com/a\nrequire example.com/c v1.0.0\n"));
    free(write_file(cdir, "c.c", "package c;\nint cv(void) { return 9; }\n"));
    char *mainc = write_file(root, "t.c",
        "package main;\n"
        "import \"example.com/a\";\n"
        "import \"example.com/c\";\n"
        "int main(void) { return a.av() + c.cv(); }\n");

    PkgContext ctx;
    pkg_ctx_init(&ctx);
    pkg_ctx_add_path(&ctx, root);
    pkg_ctx_set_offline(&ctx, 1);
    const char *files[1];
    files[0] = mainc;
    T_ASSERT(pkg_ctx_resolve_modules(&ctx, files, 1) == FAKECC_OK);
    const PkgModule *mod = pkg_find_module(&ctx, "example.com/c");
    T_ASSERT(mod != NULL && mod->version != NULL);
    T_ASSERT_STR_EQ(mod->version, "v1.0.0");

    free(mainc);
    pkg_ctx_free(&ctx);
}

int main(void) {
    test_load_and_export();
    test_cycle_detected();
    test_pkg_die_at();
    test_pkg_typedef_enum();
    test_go_style_imports();
    test_module_cache_and_modfile();
    test_mvs_picks_max();
    test_transitive_requirement();
    return t_finalize();
}
