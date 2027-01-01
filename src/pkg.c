#define _GNU_SOURCE
#include "fakecc/pkg.h"
#include "fakecc/lexer.h"
#include "fakecc/parser.h"
#include "fakecc/common.h"
#include "fakecc/sha256.h"
#include "fakecc/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The downloader needs mkdir()/system(), which only exist in the Stage0
 * (libc-linked) compiler.  The self-hosted compiler has no libc and no
 * network: it can still import anything already in the module cache, but
 * must never try to spawn git.  translate.py preprocesses with
 * -DFAKECC_SELFHOST, so this whole block disappears from v0/. */
#ifndef FAKECC_SELFHOST
#  ifdef _WIN32
#    include <direct.h>
#  else
#    include <sys/stat.h>
#  endif
#endif

/* Directory listing: Stage0 (gcc/clang) uses portable libc <dirent.h>;
 * the self-hosted dialect has no libc, so translate.py defines
 * FAKECC_SELFHOST and we go through raw Linux __syscall. */
#ifdef FAKECC_SELFHOST
/* No libc when fakecc compiles itself, so directory listing comes from the
 * runtime package, which spells it per target: getdents64 on Linux,
 * getdirentries64 on Darwin (see runtime/stdlib_*.c).  Keeping the two
 * targets' record layouts out here is the point -- Linux's dirent64 and
 * Darwin's dirent disagree on the fields after the inode. */
extern void *__fakecc_dir_open(const char *path);
extern const char *__fakecc_dir_next(void *dir);
extern int __fakecc_dir_close(void *dir);
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dirent.h>
#endif
/* ------------------------------------------------------------------ */
/* Context lifetime                                                    */
/* ------------------------------------------------------------------ */

void pkg_ctx_init(PkgContext *ctx) {
    memset(ctx, 0, sizeof(*ctx));
#ifndef FAKECC_SELFHOST
    ctx->allow_remote = 1;
#endif
}

void pkg_ctx_free(PkgContext *ctx) {
    for (int i = 0; i < ctx->npaths; i++) free(ctx->search_paths[i]);
    free(ctx->search_paths);
    for (size_t i = 0; i < ctx->npkgs; i++) {
        Package *p = ctx->pkgs[i];
        free(p->name);
        free(p->path);
        free(p->ref);
        free(p->dir);
        if (p->owns_files) {
            for (size_t f = 0; f < p->nfiles; f++)
                tu_free(&p->files[f]);
        }
        free(p->files);
        for (size_t j = 0; j < p->nfuncs; j++) {
            free(p->funcs[j].name);
            type_free(&p->funcs[j].ret_type);
            for (int k = 0; k < p->funcs[j].arity; k++)
                type_free(&p->funcs[j].param_types[k]);
            free(p->funcs[j].param_types);
        }
        free(p->funcs);
        for (size_t j = 0; j < p->nglobals; j++) {
            free(p->globals[j].name);
            type_free(&p->globals[j].type);
        }
        free(p->globals);
        typedef_registry_free(&p->typedefs);
        struct_registry_free(&p->structs);
        enum_registry_free(&p->enums);
        free(p);
    }
    free(ctx->pkgs);
    for (size_t i = 0; i < ctx->nloading; i++) free(ctx->loading[i]);
    free(ctx->loading);
    for (size_t i = 0; i < ctx->naliases; i++) free(ctx->aliases[i].qual);
    free(ctx->aliases);
    free(ctx->cache_dir);
    free(ctx->mod_dir);
    free(ctx->module_path);
    for (size_t i = 0; i < ctx->nrules; i++) {
        free(ctx->rules[i].path);
        free(ctx->rules[i].ref);
        free(ctx->rules[i].replace);
    }
    free(ctx->rules);
    for (size_t i = 0; i < ctx->nmodules; i++) {
        free(ctx->modules[i].path);
        free(ctx->modules[i].version);
        free(ctx->modules[i].dir);
        free(ctx->modules[i].sum);
    }
    free(ctx->modules);
    for (size_t i = 0; i < ctx->nseen; i++) free(ctx->seen_reqs[i]);
    free(ctx->seen_reqs);
    free(ctx->sum_path);
    memset(ctx, 0, sizeof(*ctx));
}

void pkg_ctx_add_path(PkgContext *ctx, const char *dir) {
    if (!dir || !dir[0]) return;
    for (int i = 0; i < ctx->npaths; i++)
        if (strcmp(ctx->search_paths[i], dir) == 0) return;
    ctx->search_paths = xrealloc(ctx->search_paths,
                                 (size_t)(ctx->npaths + 1) * sizeof(char *));
    ctx->search_paths[ctx->npaths++] = xstrdup(dir);
}

Package *pkg_find(const PkgContext *ctx, const char *name) {
    if (!name) return NULL;
    /* `import alias "path";` makes alias.sym resolve to that package. */
    for (size_t i = 0; i < ctx->naliases; i++)
        if (strcmp(ctx->aliases[i].qual, name) == 0) return ctx->aliases[i].pkg;
    for (size_t i = 0; i < ctx->npkgs; i++)
        if (ctx->pkgs[i]->name && strcmp(ctx->pkgs[i]->name, name) == 0)
            return ctx->pkgs[i];
    return NULL;
}

/* The cache key is (import path, module version): two imports of the same
 * path at different versions must never silently share one Package. */
Package *pkg_find_path_ver(const PkgContext *ctx, const char *path,
                           const char *version) {
    if (!path) return NULL;
    for (size_t i = 0; i < ctx->npkgs; i++) {
        Package *p = ctx->pkgs[i];
        if (!p->path || strcmp(p->path, path) != 0) continue;
        if (!version) return p;
        if (p->ref && strcmp(p->ref, version) == 0) return p;
    }
    return NULL;
}

Package *pkg_find_path(const PkgContext *ctx, const char *path) {
    return pkg_find_path_ver(ctx, path, NULL);
}

/* Register a source-level qualifier that differs from the package clause. */
static void register_alias(PkgContext *ctx, const char *qual, Package *pkg) {
    if (!qual || !pkg || !pkg->name || strcmp(qual, pkg->name) == 0) return;
    for (size_t i = 0; i < ctx->naliases; i++)
        if (strcmp(ctx->aliases[i].qual, qual) == 0) {
            ctx->aliases[i].pkg = pkg;
            return;
        }
    if (ctx->naliases >= ctx->cap_aliases) {
        ctx->cap_aliases = ctx->cap_aliases ? ctx->cap_aliases * 2 : 4;
        ctx->aliases = xrealloc(ctx->aliases,
                                ctx->cap_aliases * sizeof(PkgAlias));
    }
    ctx->aliases[ctx->naliases].qual = xstrdup(qual);
    ctx->aliases[ctx->naliases].pkg = pkg;
    ctx->naliases++;
}

const PkgFuncExport *pkg_find_func(const Package *pkg, const char *name) {
    for (size_t i = 0; i < pkg->nfuncs; i++)
        if (strcmp(pkg->funcs[i].name, name) == 0) return &pkg->funcs[i];
    return NULL;
}

const PkgGlobalExport *pkg_find_global(const Package *pkg, const char *name) {
    for (size_t i = 0; i < pkg->nglobals; i++)
        if (strcmp(pkg->globals[i].name, name) == 0) return &pkg->globals[i];
    return NULL;
}

const Type *pkg_find_typedef(const Package *pkg, const char *name) {
    return typedef_registry_find(&pkg->typedefs, name);
}

const StructDef *pkg_find_struct(const Package *pkg, const char *name) {
    return struct_registry_find_c(&pkg->structs, name);
}

const EnumDef *pkg_find_enum(const Package *pkg, const char *name) {
    return enum_registry_find((EnumRegistry *)&pkg->enums, name);
}

const EnumConstant *pkg_find_enum_const(const Package *pkg, const char *name) {
    return enum_registry_find_constant(&pkg->enums, name);
}

const char *pkg_suggest_export(const PkgContext *ctx, const char *name) {
    for (size_t i = 0; i < ctx->npkgs; i++) {
        Package *p = ctx->pkgs[i];
        if (pkg_find_func(p, name) || pkg_find_global(p, name)
            || pkg_find_typedef(p, name) || pkg_find_enum_const(p, name))
            return p->name;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Struct / typedef cloning                                            */
/* ------------------------------------------------------------------ */

void pkg_clone_struct_into(StructRegistry *dst, const StructDef *src) {
    if (fakecc_had_error()) return;
    StructDef *exist = struct_registry_find(dst, src->tag);
    if (exist) {
        if (exist->num_members == src->num_members
            && exist->size == src->size
            && exist->is_union == src->is_union)
            return; /* already present with matching shape */
        die_at(src->loc.file, src->loc.line, src->loc.col,
               "conflicting definitions of '%s%s'",
               src->is_union ? "union " : "struct ", src->tag);
        return;
    }
    StructDef *sd = struct_registry_add(dst, src->tag, src->loc);
    sd->is_union = src->is_union;
    sd->is_class = src->is_class;
    sd->is_interface = src->is_interface;
    sd->is_packed = src->is_packed;
    sd->is_big_endian = src->is_big_endian;
    for (int i = 0; i < src->num_members; i++) {
        struct_def_push_member(sd, src->members[i].name,
                               src->members[i].type,
                               src->members[i].bit_width);
        sd->members[sd->num_members - 1].is_private =
            src->members[i].is_private;
        /* Preserve packed bitfield offsets from the source layout. */
        if (src->members[i].bit_width > 0) {
            sd->members[sd->num_members - 1].offset = src->members[i].offset;
            sd->members[sd->num_members - 1].bit_offset = src->members[i].bit_offset;
        }
    }
    /* Prefer the source's finished size/align over re-layout, so incomplete
     * clones and bitfield packs stay ABI-identical. */
    sd->size = src->size;
    sd->align = src->align;
    if (sd->canonical_type) {
        sd->canonical_type->width = sd->size;
    }
}

static const StructDef *pkg_lookup_struct_any(const Package *pkg, const char *tag) {
    if (!pkg || !tag) return NULL;
    const StructDef *sd = pkg_find_struct(pkg, tag);
    if (sd) return sd;
    for (size_t f = 0; f < pkg->nfiles; f++) {
        sd = struct_registry_find_c(&pkg->files[f].structs, tag);
        if (sd) return sd;
    }
    return NULL;
}

static void pkg_clone_type_structs(StructRegistry *dst, const Package *pkg, const Type *ty) {
    while (ty) {
        if (ty->kind == TY_PTR) {
            ty = ty->pointee;
        } else if (ty->kind == TY_ARRAY) {
            ty = ty->elem_type;
        } else {
            break;
        }
    }
    if (!ty || ty->kind != TY_STRUCT || !ty->tag) return;
    if (struct_registry_find(dst, ty->tag)) return;
    const StructDef *nested = pkg_lookup_struct_any(pkg, ty->tag);
    if (nested) pkg_clone_struct_from_pkg(dst, pkg, nested);
}

void pkg_clone_struct_from_pkg(StructRegistry *dst, const Package *pkg,
                               const StructDef *src) {
    if (!src || fakecc_had_error()) return;
    int existed = struct_registry_find(dst, src->tag) != NULL;
    pkg_clone_struct_into(dst, src);
    if (existed || !pkg || fakecc_had_error()) return;
    for (int i = 0; i < src->num_members; i++) {
        pkg_clone_type_structs(dst, pkg, &src->members[i].type);
    }
}

void pkg_import_typedef(TranslationUnit *tu, const char *name, const Type *src,
                        const Package *pkg) {
    const Type *exist = typedef_registry_find(&tu->typedefs, name);
    if (exist) return; /* local wins; plan: never inject over a local decl */
    Type t = type_clone(*src);
    if (t.kind == TY_STRUCT && t.tag) {
        const StructDef *sd = pkg_find_struct(pkg, t.tag);
        if (!sd)
            sd = struct_registry_find_c(&tu->structs, t.tag);
        if (sd)
            pkg_clone_struct_from_pkg(&tu->structs, pkg, sd);
        /* Refresh width from the (possibly just-cloned) local registry. */
        StructDef *local = struct_registry_find(&tu->structs, t.tag);
        if (local) t.width = local->size;
    } else if (t.kind == TY_PTR && t.pointee && t.pointee->kind == TY_STRUCT
               && t.pointee->tag) {
        const StructDef *sd = pkg_find_struct(pkg, t.pointee->tag);
        if (sd)
            pkg_clone_struct_from_pkg(&tu->structs, pkg, sd);
    }
    typedef_registry_add(&tu->typedefs, name, t);
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static char *path_join(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    int slash = (na > 0 && a[na - 1] != '/');
    char *p = xmalloc(na + (size_t)slash + nb + 1);
    memcpy(p, a, na);
    if (slash) p[na++] = '/';
    memcpy(p + na, b, nb + 1);
    return p;
}

static char *read_file(const char *path) {
    if (fakecc_had_error()) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "fakecc: cannot open '%s'\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = xmalloc((size_t)size + 1);
    size_t nread = fread(buf, 1, (size_t)size, f);
    buf[nread] = '\0';
    fclose(f);
    return buf;
}

/* Directory listing, per target rather than per compiler: the self-hosted
 * build has no libc, so the runtime supplies these three (getdents64 on
 * Linux, getdirentries64 on Darwin -- see runtime/stdlib_*.c).  Wrapping
 * libc's version the same way keeps every caller below a single path, and
 * keeps the two dirent layouts out of this file. */
#ifdef FAKECC_SELFHOST
extern void *__fakecc_dir_open(const char *path);
extern const char *__fakecc_dir_next(void *dir);
extern int __fakecc_dir_close(void *dir);
static void *pkg_dir_open(const char *path) { return __fakecc_dir_open(path); }
static const char *pkg_dir_next(void *dir) { return __fakecc_dir_next(dir); }
static void pkg_dir_close(void *dir) { (void)__fakecc_dir_close(dir); }
#elif defined(_WIN32)
typedef struct {
    HANDLE h;
    WIN32_FIND_DATAA data;
    char name[MAX_PATH];
    int have;
} WinDir;

static void *pkg_dir_open(const char *path) {
    char pattern[MAX_PATH];
    size_t n = strlen(path);
    if (n + 3 >= sizeof pattern) return NULL;
    memcpy(pattern, path, n);
    if (n && pattern[n - 1] != '/' && pattern[n - 1] != '\\')
        pattern[n++] = '\\';
    pattern[n++] = '*';
    pattern[n] = '\0';
    WinDir *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->h = FindFirstFileA(pattern, &w->data);
    if (w->h == INVALID_HANDLE_VALUE) { free(w); return NULL; }
    w->have = 1;
    return w;
}

static const char *pkg_dir_next(void *dir) {
    WinDir *w = dir;
    while (w->have) {
        memcpy(w->name, w->data.cFileName, MAX_PATH);
        int skip = strcmp(w->name, ".") == 0 || strcmp(w->name, "..") == 0;
        w->have = FindNextFileA(w->h, &w->data) ? 1 : 0;
        if (!skip) return w->name;
    }
    return NULL;
}

static void pkg_dir_close(void *dir) {
    WinDir *w = dir;
    if (!w) return;
    if (w->h != INVALID_HANDLE_VALUE) FindClose(w->h);
    free(w);
}
#else
static void *pkg_dir_open(const char *path) { return (void *)opendir(path); }
static const char *pkg_dir_next(void *dir) {
    struct dirent *e = readdir((DIR *)dir);
    return e ? (const char *)e->d_name : 0;
}
static void pkg_dir_close(void *dir) { closedir((DIR *)dir); }
#endif

static int source_suffix_len(const char *name) {
    size_t n = strlen(name);
    if (n >= 4 && strcmp(name + n - 4, ".cpp") == 0) return 4;
    if (n >= 4 && strcmp(name + n - 4, ".cxx") == 0) return 4;
    if (n >= 3 && strcmp(name + n - 3, ".cc") == 0) return 3;
    if (n >= 2 && strcmp(name + n - 2, ".C") == 0) return 2;
    if (n >= 2 && strcmp(name + n - 2, ".c") == 0) return 2;
    return 0;
}

/* Every supported source in a package directory, sorted by name.  The compile cache needs a
 * stable list to fingerprint the package's bytes with; going through
 * pkg_dir_* keeps the selfhost build working, where opendir(3) does not
 * exist.  Returns a malloc'd array of malloc'd names, or NULL if the
 * directory cannot be opened.  Every .c is listed, including ones the target
 * would skip (c_file_matches_target): a fingerprint that changed when an
 * unrelated file changed only costs a cache miss. */
char **pkg_list_sources(const char *dir, size_t *n_out) {
    *n_out = 0;
    void *d = pkg_dir_open(dir);
    if (!d) return NULL;
    char **names = NULL;
    size_t n = 0, cap = 0;
    const char *e;
    while ((e = pkg_dir_next(d))) {
        if (!source_suffix_len(e)) continue;
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **t = realloc(names, ncap * sizeof *names);
            if (!t) break;
            names = t;
            cap = ncap;
        }
        names[n] = xstrdup(e);
        if (!names[n]) break;
        n++;
    }
    pkg_dir_close(d);
    for (size_t i = 1; i < n; i++) {   /* insertion sort: n is small */
        char *v = names[i];
        size_t j = i;
        while (j > 0 && strcmp(names[j - 1], v) > 0) {
            names[j] = names[j - 1];
            j--;
        }
        names[j] = v;
    }
    *n_out = n;
    return names;
}

static int is_dir(const char *path) {
    void *d = pkg_dir_open(path);
    if (!d) return 0;
    pkg_dir_close(d);
    return 1;
}

/* 1 when dir carries its own module file: a nested module whose subtree
 * belongs to a different build-list entry, so parent scans skip it. */
static int dir_has_modfile(const char *dir) {
    char *p = path_join(dir, "fakecc.mod");
    FILE *f = fopen(p, "rb");
    free(p);
    if (!f) return 0;
    fclose(f);
    return 1;
}

/* Defined below; declared here because the self-host directory probe runs
 * before it in this file. */
static int c_file_matches_target(const char *name);

/* True if dir contains at least one supported source for the current target. */
static int dir_has_c(const char *dir) {
    void *d = pkg_dir_open(dir);
    if (!d) return 0;
    int found = 0;
    const char *name;
    while ((name = pkg_dir_next(d)) != NULL) {
        if (source_suffix_len(name) && c_file_matches_target(name)) { found = 1; break; }
    }
    pkg_dir_close(d);
    return found;
}

/* Find <search>/name/ that contains a supported source. Caller frees. */
static char *find_pkg_dir(PkgContext *ctx, const char *name) {
    for (int i = 0; i < ctx->npaths; i++) {
        char *cand = path_join(ctx->search_paths[i], name);
        if (is_dir(cand) && dir_has_c(cand))
            return cand;
        free(cand);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Go-style import paths, fakecc.mod and the module cache               */
/* ------------------------------------------------------------------ */

static int safe_path_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9')
        || c == '.' || c == '-' || c == '_' || c == '/' || c == '@';
}

/* Import paths come from source text and end up in shell commands, so keep
 * the alphabet tiny: no spaces, quotes, '..', '$', ';', backticks, etc. */
static int valid_import_path(const char *p) {
    size_t n;
    if (!p || !p[0]) return 0;
    n = strlen(p);
    if (p[0] == '/' || p[n - 1] == '/') return 0;
    for (size_t i = 0; i < n; i++) {
        if (!safe_path_char(p[i])) return 0;
        if (p[i] == '/' && p[i + 1] == '/') return 0;
        if (p[i] == '.' && p[i + 1] == '.') return 0;
    }
    return 1;
}

static int valid_ref(const char *r) {
    if (!r) return 1;
    if (!r[0]) return 0;
    for (size_t i = 0; r[i]; i++)
        if (!((r[i] >= 'a' && r[i] <= 'z') || (r[i] >= 'A' && r[i] <= 'Z')
              || (r[i] >= '0' && r[i] <= '9')
              || r[i] == '.' || r[i] == '-' || r[i] == '_'))
            return 0;
    return 1;
}

/* A path whose first segment is a domain (contains '.') can be remote. */
static int is_remote_path(const char *p) {
    const char *slash = strchr(p, '/');
    if (!slash) return 0;
    for (const char *q = p; q < slash; q++)
        if (*q == '.') return 1;
    return 0;
}

static char *substr_n(const char *s, size_t n) {
    char *r = xmalloc(n + 1);
    memcpy(r, s, n);
    r[n] = '\0';
    return r;
}

/* ------------------------------------------------------------------ */
/* Semantic versions                                                   */
/* ------------------------------------------------------------------ */

void pkg_version_free(PkgVersion *v) {
    if (!v) return;
    free(v->pre);
    v->pre = NULL;
    v->valid = 0;
}

/* Read the leading decimal number, or NULL when there is none / it
 * overflows.  Two's-complement wraparound is avoided by comparing against
 * the largest value that still fits. */
static const char *parse_uint(const char *p, unsigned long long *out) {
    unsigned long long v = 0;
    unsigned long long limit = ~(unsigned long long)0;
    if (*p < '0' || *p > '9') return NULL;
    /* Semver forbids leading zeros ("v1.02.0" is not a version). */
    if (p[0] == '0' && p[1] >= '0' && p[1] <= '9') return NULL;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > (limit - d) / 10) return NULL;
        v = v * 10 + d;
        p++;
    }
    *out = v;
    return p;
}

static int valid_pre_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')
        || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
}

int pkg_version_parse(const char *s, PkgVersion *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!s || s[0] != 'v' || !s[1]) return -1;
    const char *p = s + 1;
    p = parse_uint(p, &out->major);
    if (!p) return -1;
    out->minor = 0;
    out->patch = 0;
    if (*p == '.') {
        p = parse_uint(p + 1, &out->minor);
        if (!p) return -1;
        if (*p == '.') {
            p = parse_uint(p + 1, &out->patch);
            if (!p) return -1;
        }
    }
    if (*p == '-') {
        const char *ps = ++p;
        while (*p && valid_pre_char(*p) && *p != '+') p++;
        if (p == ps) return -1;
        /* No empty identifiers: "a..b", ".a", "a." are all invalid. */
        if (ps[0] == '.' || p[-1] == '.') return -1;
        for (const char *q = ps; q + 1 < p; q++)
            if (q[0] == '.' && q[1] == '.') return -1;
        out->pre = xmalloc((size_t)(p - ps) + 1);
        memcpy(out->pre, ps, (size_t)(p - ps));
        out->pre[p - ps] = '\0';
    }
    if (*p == '+') {
        const char *ms = ++p;
        while (*p && ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z')
                      || (*p >= 'A' && *p <= 'Z') || *p == '.' || *p == '-')) p++;
        if (p == ms) return -1;
        /* Go rejects build metadata outright; +incompatible is the one
         * exception, because it records that the module predates modules. */
        if (!((size_t)(p - ms) == 12 && memcmp(ms, "incompatible", 12) == 0))
            return -1;
        out->incompatible = 1;
    }
    if (*p) return -1;
    out->valid = 1;
    return 0;
}

/* Compare two dot-separated pre-release strings the way semver does:
 * numeric identifiers compare numerically and sort before alphanumeric
 * ones, and a shorter identifier list sorts first when it is a prefix. */
static int cmp_pre(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return 1;                   /* release outranks pre-release */
    if (!b) return -1;
    while (1) {
        const char *ae = a, *be = b;
        int a_num = 1, b_num = 1;
        while (*ae && *ae != '.') ae++;
        while (*be && *be != '.') be++;
        size_t an = (size_t)(ae - a), bn = (size_t)(be - b);
        for (size_t i = 0; i < an; i++)
            if (a[i] < '0' || a[i] > '9') a_num = 0;
        for (size_t i = 0; i < bn; i++)
            if (b[i] < '0' || b[i] > '9') b_num = 0;
        if (a_num && b_num) {
            const char *az = a, *bz = b;
            while (az < ae && *az == '0') az++;
            while (bz < be && *bz == '0') bz++;
            size_t al = (size_t)(ae - az), bl = (size_t)(be - bz);
            if (al != bl) return al < bl ? -1 : 1;
            if (al) {
                int c = strncmp(az, bz, al);
                if (c) return c < 0 ? -1 : 1;
            }
        } else if (a_num != b_num) {
            return a_num ? -1 : 1;
        } else {
            int c = strncmp(a, b, an < bn ? an : bn);
            if (c) return c < 0 ? -1 : 1;
            if (an != bn) return an < bn ? -1 : 1;
        }
        if (!*ae && !*be) return 0;
        if (!*ae) return -1;
        if (!*be) return 1;
        a = ae + 1;
        b = be + 1;
    }
}

int pkg_version_cmp(const PkgVersion *a, const PkgVersion *b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    int c = cmp_pre(a->pre, b->pre);
    if (c) return c;
    if (a->incompatible != b->incompatible)
        return a->incompatible ? 1 : -1;
    return 0;
}

static char *append_uint(char *dst, unsigned long long v) {
    char tmp[24];
    int n = 0;
    if (v == 0) { *dst++ = '0'; return dst; }
    while (v) { tmp[n++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (n) *dst++ = tmp[--n];
    return dst;
}

char *pkg_version_string(const PkgVersion *v) {
    size_t n = 64 + (v->pre ? strlen(v->pre) : 0);
    char *s = xmalloc(n);
    char *p = s;
    *p++ = 'v';
    p = append_uint(p, v->major);
    *p++ = '.';
    p = append_uint(p, v->minor);
    *p++ = '.';
    p = append_uint(p, v->patch);
    if (v->pre) { *p++ = '-'; memcpy(p, v->pre, strlen(v->pre)); p += strlen(v->pre); }
    if (v->incompatible) { memcpy(p, "+incompatible", 13); p += 13; }
    *p = '\0';
    return s;
}

char *pkg_version_normalize(const char *ref) {
    PkgVersion v;
    if (!ref || pkg_version_parse(ref, &v) != 0) return NULL;
    char *s = pkg_version_string(&v);
    pkg_version_free(&v);
    return s;
}

int pkg_version_is_canonical(const char *ref) {
    char *n = pkg_version_normalize(ref);
    int ok = n && strcmp(n, ref) == 0;
    free(n);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Module paths and major-version suffixes                             */
/* ------------------------------------------------------------------ */

/* "github.com/u/r/v2" -> 2; "github.com/u/r" -> 0.  Only the last path
 * element counts, and v0/v1 are never suffixes (enough to keep the pair
 * unambiguous while accepting nested /vN directories that are not
 * modules). */
int pkg_module_major(const char *mpath) {
    if (!mpath) return 0;
    const char *slash = strrchr(mpath, '/');
    const char *seg = slash ? slash + 1 : mpath;
    if (seg[0] != 'v' || !seg[1]) return 0;
    int n = 0;
    for (const char *q = seg + 1; *q; q++) {
        if (*q < '0' || *q > '9') return 0;
        n = n * 10 + (*q - '0');
        if (n > 1000000) return 0;
    }
    return n >= 2 ? n : 0;
}

char *pkg_module_repo_path(const char *mpath) {
    if (!mpath) return NULL;
    int major = pkg_module_major(mpath);
    if (!major) return xstrdup(mpath);
    const char *slash = strrchr(mpath, '/');
    return substr_n(mpath, (size_t)(slash - mpath));
}

/* Repository root of a module path: host/owner/repo (host/repo when the
 * path has only two segments).  A module may live deeper than that; the
 * remainder is the subdirectory that holds it. */
static char *module_repo_root(const char *mpath) {
    /* Drop a major suffix first: "example.com/c/v2" lives in example.com/c. */
    char *base = pkg_module_repo_path(mpath);
    int seg = 0;
    size_t cut = strlen(base);
    for (size_t i = 0; base[i]; i++) {
        if (base[i] != '/') continue;
        seg++;
        if (seg == 3) { cut = i; break; }
    }
    if (seg < 3) return base;                 /* host/repo: the whole path */
    char *root = substr_n(base, cut);
    free(base);
    return root;
}

/* Subdirectory inside the repository that holds the module, or "" when the
 * module is the repository root.  A leading "vN" element is the major
 * suffix, not a directory. */
static char *module_subdir(const char *mpath) {
    char *root = module_repo_root(mpath);
    size_t n = strlen(root);
    char *rest = xstrdup(mpath + n + (mpath[n] == '/' ? 1 : 0));
    free(root);
    if (pkg_module_major(rest) >= 2) {
        char *slash = strrchr(rest, '/');
        char *trimmed = slash ? substr_n(rest, (size_t)(slash - rest))
                              : xstrdup("");
        free(rest);
        rest = trimmed;
    }
    return rest;
}

/* Go's module-cache escaping: an uppercase letter becomes '!' plus its
 * lowercase form, so paths that differ only in case never share a
 * directory. */
static char *escape_module_path(const char *p) {
    size_t extra = 0;
    for (const char *q = p; *q; q++)
        if (*q >= 'A' && *q <= 'Z') extra++;
    char *out = xmalloc(strlen(p) + extra + 1);
    size_t k = 0;
    for (const char *q = p; *q; q++) {
        if (*q >= 'A' && *q <= 'Z') {
            out[k++] = '!';
            out[k++] = (char)(*q + ('a' - 'A'));
        } else {
            out[k++] = *q;
        }
    }
    out[k] = '\0';
    return out;
}

/* The git tag that releases `mpath` at `version`: a module in a
 * subdirectory is tagged "<subdir>/vX.Y.Z", exactly like Go. */
static char *module_release_tag(const char *mpath, const char *version) {
    char *sub = module_subdir(mpath);
    char *tag;
    if (!sub[0]) {
        tag = xstrdup(version);
    } else {
        size_t need = strlen(sub) + strlen(version) + 2;
        tag = xmalloc(need);
        snprintf(tag, need, "%s/%s", sub, version);
    }
    free(sub);
    return tag;
}

/* 1 when `version` may be used with `mpath`: a module below v2 must not
 * live at a /vN path, and a /vN path must carry a matching major. */
static int module_version_matches(const char *mpath, const char *version,
                                  int *want_major) {
    PkgVersion v;
    *want_major = 0;
    if (!version) return 1;
    if (pkg_version_parse(version, &v) != 0) return 1;   /* validated elsewhere */
    int suffix = pkg_module_major(mpath);
    int ok;
    if (suffix == 0) {
        ok = (v.major < 2) || v.incompatible;
    } else {
        ok = ((int)v.major == suffix);
    }
    if (!ok) *want_major = suffix ? suffix : (int)v.major;
    pkg_version_free(&v);
    return ok;
}

/* Report a version whose major disagrees with the module path. */
static void die_module_version(const char *mpath, const char *version,
                               int want_major, SourceLoc loc) {
    if (pkg_module_major(mpath) == 0) {
        die_at(loc.file, loc.line, loc.col,
               "module '%s' requires %s: a v%d module needs a '/v%d' path "
               "(or a v%d.x.y+incompatible version)",
               mpath, version, want_major, want_major, want_major);
    } else {
        int suffix = pkg_module_major(mpath);
        die_at(loc.file, loc.line, loc.col,
               "module path '%s' carries the /v%d suffix but requires %s "
               "(expected v%d.x.y)", mpath, suffix, version, suffix);
    }
}

/* 1 when the requirement is legal for that module path; reports and
 * returns 0 otherwise. */
static int check_module_requirement(const char *mpath, const char *version,
                                    SourceLoc loc) {
    int want = 0;
    if (!version || module_version_matches(mpath, version, &want)) return 1;
    die_module_version(mpath, version, want, loc);
    return 0;
}

/* ------------------------------------------------------------------ */
/* fakecc.mod                                                          */
/* ------------------------------------------------------------------ */

static char *dir_name_of(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *back = strrchr(path, '\\');
    if (back && (!slash || back > slash)) slash = back;
    if (!slash) return xstrdup(".");
    if (slash == path) return xstrdup("/");
    return substr_n(path, (size_t)(slash - path));
}

char *pkg_default_cache_dir(void) {
    const char *env = getenv("FAKECC_MODCACHE");
    if (env && env[0]) return xstrdup(env);
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = getenv("USERPROFILE");
    if (!home || !home[0]) return xstrdup(".fakecc/pkg/mod");
    return path_join(home, ".fakecc/pkg/mod");
}

static char *cache_root(PkgContext *ctx) {
    if (ctx->cache_dir) return xstrdup(ctx->cache_dir);
    return pkg_default_cache_dir();
}

void pkg_ctx_set_cache_dir(PkgContext *ctx, const char *dir) {
    if (!dir || !dir[0]) return;
    free(ctx->cache_dir);
    ctx->cache_dir = xstrdup(dir);
}

void pkg_ctx_set_offline(PkgContext *ctx, int offline) {
    ctx->offline = offline ? 1 : 0;
}

/* ---- fakecc.mod ---------------------------------------------------- */

static void mod_add_rule(PkgContext *ctx, const char *path, const char *ref,
                         const char *replace, int is_exclude, int is_retract,
                         int is_indirect) {
    ModRule *r = NULL;
    for (size_t i = 0; i < ctx->nrules; i++) {
        ModRule *c = &ctx->rules[i];
        if (strcmp(c->path, path) != 0) continue;
        if (c->is_exclude != is_exclude || c->is_retract != is_retract) continue;
        /* exclude/retract entries are keyed by version too: one module may
         * exclude several versions. */
        if ((is_exclude || is_retract) && (!ref || !c->ref
                                           || strcmp(c->ref, ref) != 0))
            continue;
        r = c;
        break;
    }
    if (!r) {
        if (ctx->nrules >= ctx->cap_rules) {
            ctx->cap_rules = ctx->cap_rules ? ctx->cap_rules * 2 : 4;
            ctx->rules = xrealloc(ctx->rules,
                                  ctx->cap_rules * sizeof(ModRule));
        }
        r = &ctx->rules[ctx->nrules++];
        memset(r, 0, sizeof(*r));
        r->path = xstrdup(path);
        r->is_exclude = is_exclude;
        r->is_retract = is_retract;
    }
    if (ref) { free(r->ref); r->ref = xstrdup(ref); }
    if (replace) { free(r->replace); r->replace = xstrdup(replace); }
    if (is_indirect) r->is_indirect = 1;
}

int pkg_ctx_load_modfile(PkgContext *ctx, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return -1; }
    char *buf = xmalloc((size_t)sz + 1);
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    free(ctx->mod_dir);
    ctx->mod_dir = dir_name_of(path);

    char *p = buf;
    int in_require = 0, in_retract = 0;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = '\0'; p = nl + 1; }
        else p += strlen(p);
        /* A `// indirect` marker only exists inside the comment we are
         * about to strip, so look for it first. */
        int indirect = strstr(line, "indirect") != NULL;
        char *comment = strstr(line, "//");
        if (comment) *comment = '\0';
        char *words[8];
        int nw = 0;
        char *q = line;
        while (*q && nw < 8) {
            while (*q == ' ' || *q == '\t' || *q == '\r') q++;
            if (!*q) break;
            words[nw++] = q;
            while (*q && *q != ' ' && *q != '\t' && *q != '\r') q++;
            if (*q) *q++ = '\0';
        }
        if (nw == 0) continue;
        if (in_require) {
            if (strcmp(words[0], ")") == 0) { in_require = 0; continue; }
            mod_add_rule(ctx, words[0], nw >= 2 ? words[1] : NULL, NULL,
                         0, 0, indirect);
            continue;
        }
        if (in_retract) {
            if (strcmp(words[0], ")") == 0) { in_retract = 0; continue; }
            mod_add_rule(ctx, ctx->module_path ? ctx->module_path : "",
                         words[0], NULL, 0, 1, 0);
            continue;
        }
        if (strcmp(words[0], "module") == 0 && nw >= 2) {
            free(ctx->module_path);
            ctx->module_path = xstrdup(words[1]);
        } else if (strcmp(words[0], "require") == 0) {
            if (nw >= 2 && strcmp(words[1], "(") == 0) { in_require = 1; continue; }
            if (nw >= 2)
                mod_add_rule(ctx, words[1], nw >= 3 ? words[2] : NULL, NULL,
                             0, 0, indirect);
        } else if (strcmp(words[0], "exclude") == 0 && nw >= 3) {
            mod_add_rule(ctx, words[1], words[2], NULL, 1, 0, 0);
        } else if (strcmp(words[0], "retract") == 0) {
            if (nw >= 2 && strcmp(words[1], "(") == 0) { in_retract = 1; continue; }
            mod_add_rule(ctx, ctx->module_path ? ctx->module_path : "",
                         nw >= 2 ? words[1] : NULL, NULL, 0, 1, 0);
        } else if (strcmp(words[0], "replace") == 0) {
            int arrow = -1;
            for (int i = 1; i < nw; i++)
                if (strcmp(words[i], "=>") == 0) { arrow = i; break; }
            if (arrow >= 1 && arrow + 1 < nw) {
                const char *d = words[arrow + 1];
                int absolute = d[0] == '/' || d[0] == '\\'
                            || (d[1] == ':' && d[0] >= 'A' && d[0] <= 'z');
                char *resolved;
                if (absolute) resolved = xstrdup(d);
                else resolved = path_join(ctx->mod_dir, d);
                mod_add_rule(ctx, words[1], NULL, resolved, 0, 0, 0);
                free(resolved);
            }
        }
        /* `go`, `toolchain`, `godebug`, `tool` and unknown directives are
         * accepted and ignored: the dialect has no separate toolchain. */
    }
    free(buf);
    return 0;
}

/* Longest matching rule; a repository rule covers all its subpackages. */
static const ModRule *find_rule(const PkgContext *ctx, const char *path) {
    const ModRule *best = NULL;
    size_t bestlen = 0;
    for (size_t i = 0; i < ctx->nrules; i++) {
        if (ctx->rules[i].is_exclude || ctx->rules[i].is_retract) continue;
        const char *r = ctx->rules[i].path;
        size_t n = strlen(r);
        if (!n) continue;
        if (n >= bestlen && strncmp(path, r, n) == 0
            && (path[n] == '\0' || path[n] == '/')) {
            best = &ctx->rules[i];
            bestlen = n;
        }
    }
    return best;
}

/* 1 when fakecc.mod excludes exactly this (path, version) pair. */
static int mod_version_excluded(const PkgContext *ctx, const char *path,
                                const char *version) {
    if (!version) return 0;
    for (size_t i = 0; i < ctx->nrules; i++) {
        const ModRule *r = &ctx->rules[i];
        if (!r->is_exclude || !r->ref) continue;
        if (strcmp(r->path, path) != 0) continue;
        if (strcmp(r->ref, version) == 0) return 1;
        /* Accept a non-canonical spelling in the file (v1.0 for v1.0.0). */
        char *n = pkg_version_normalize(r->ref);
        int same = n && strcmp(n, version) == 0;
        free(n);
        if (same) return 1;
    }
    return 0;
}

/* ---- remote fetching ------------------------------------------------ */

#ifndef FAKECC_SELFHOST
static void ensure_dirs(const char *path) {
    char buf[1024];
    size_t n = strlen(path);
    if (n >= sizeof(buf)) return;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            char save = buf[i];
            buf[i] = '\0';
#ifdef _WIN32
            _mkdir(buf);
#else
            mkdir(buf, 0755);
#endif
            buf[i] = save;
        }
    }
}


/* "v1.2.3" with nth=1 -> "v1", nth=2 -> "v1.2"; NULL when there are
 * fewer dots.  A canonical version is not always the git tag: repos tag
 * v1.0 and the module system normalises it to v1.0.0, so the fetch below
 * has to try the shortened spellings too. */
static char *truncate_at_dot(const char *v, int nth) {
    int seen = 0;
    for (const char *p = v; *p; p++) {
        if (*p == '.' && ++seen == nth)
            return substr_n(v, (size_t)(p - v));
    }
    return NULL;
}

/* Clone a repository into dst.  Everything interpolated into the command
 * has passed valid_import_path()/valid_ref(), so no shell metacharacter
 * can reach system(). */
static int fetch_repo(const char *host, const char *repo, const char *ref,
                      const char *dst, SourceLoc loc) {
    (void)loc;
    size_t url_n = strlen(host) + strlen(repo) + 16;
    char *url = xmalloc(url_n);
    snprintf(url, url_n, "https://%s/%s", host, repo);
    size_t cmd_n = url_n + strlen(dst) * 3
                 + (ref ? strlen(ref) : 0) + 256;
    char *cmd = xmalloc(cmd_n);
    ensure_dirs(dst);
    snprintf(cmd, cmd_n,
             "git clone --quiet --depth 1 \"%s\" \"%s\"", url, dst);
    int ok = (system(cmd) == 0);
    if (ok && ref && ref[0] && strcmp(ref, "HEAD") != 0) {
        char *tries[3];
        int ntries = 0;
        tries[ntries++] = xstrdup(ref);
        char *short2 = truncate_at_dot(ref, 2);
        if (short2) tries[ntries++] = short2;
        char *short1 = truncate_at_dot(ref, 1);
        if (short1) tries[ntries++] = short1;
        int checked_out = 0;
        for (int i = 0; i < ntries && !checked_out; i++) {
            snprintf(cmd, cmd_n,
                     "git -C \"%s\" fetch --quiet --depth 1 origin \"%s\" "
                     "&& git -C \"%s\" checkout --quiet FETCH_HEAD",
                     dst, tries[i], dst);
            if (system(cmd) == 0) checked_out = 1;
        }
        if (!checked_out)
            fprintf(stderr,
                    "fakecc: warning: cannot check out ref '%s' in '%s'; "
                    "using the default branch\n", ref, dst);
        for (int i = 0; i < ntries; i++) free(tries[i]);
    }
    free(cmd);
    free(url);
    return ok && is_dir(dst);
}
#endif

/* Resolve a remote import path to a directory: cache hit, or a download.
 *   spec = host/owner/repo[/sub...]
 *   cache = <root>/<host>/<owner>/<repo>@<ref-or-HEAD>[/sub...]
 */
static char *resolve_remote(PkgContext *ctx, const char *spec,
                            const char *ref, SourceLoc loc) {
    const char *s1 = strchr(spec, '/');
    const char *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
    const char *s3 = s2 ? strchr(s2 + 1, '/') : NULL;
    if (!s1 || !s2) {
        die_at(loc.file, loc.line, loc.col,
               "invalid remote import path '%s' (want host/owner/repo)", spec);
        return NULL;
    }
    char *host = substr_n(spec, (size_t)(s1 - spec));
    const char *repo_end = s3 ? s3 : spec + strlen(spec);
    char *repo = substr_n(s1 + 1, (size_t)(repo_end - (s1 + 1)));
    const char *sub = s3 ? s3 + 1 : NULL;
    const char *tag = (ref && ref[0]) ? ref : "HEAD";

    char *root = cache_root(ctx);
    size_t need = strlen(root) + strlen(host) + strlen(repo)
                + strlen(tag) + 8;
    char *key = xmalloc(need);
    snprintf(key, need, "%s/%s/%s@%s", root, host, repo, tag);
    char *dir = sub ? path_join(key, sub) : xstrdup(key);

    if (!is_dir(key)) {
#ifdef FAKECC_SELFHOST
        die_at(loc.file, loc.line, loc.col,
               "package '%s' is not in the module cache (%s); the self-hosted "
               "compiler cannot fetch it - pre-populate FAKECC_MODCACHE",
               spec, root);
        free(dir);
        dir = NULL;
#else
        if (ctx->offline || !ctx->allow_remote) {
            die_at(loc.file, loc.line, loc.col,
                   "package '%s' is not cached and network fetching is "
                   "disabled (FAKECC_PKG_OFFLINE)", spec);
            free(dir);
            dir = NULL;
        } else {
            fprintf(stderr, "fakecc: fetching %s@%s\n", spec, tag);
            if (!fetch_repo(host, repo, ref, key, loc)) {
                die_at(loc.file, loc.line, loc.col,
                       "failed to fetch '%s' (git clone failed); install git "
                       "or pre-populate FAKECC_MODCACHE", spec);
                free(dir);
                dir = NULL;
            }
        }
#endif
    }
    if (dir && (!is_dir(dir) || !dir_has_c(dir))) {
        die_at(loc.file, loc.line, loc.col,
               "package '%s' has no .c sources in '%s'", spec, dir);
        free(dir);
        dir = NULL;
    }
    free(root);
    free(host);
    free(repo);
    free(key);
    return dir;
}

/* Look up an import path under every search root, Go-style: the path maps
 * directly onto nested directories. */
static char *find_pkg_dir_path(PkgContext *ctx, const char *path) {
    for (int i = 0; i < ctx->npaths; i++) {
        char *cand = path_join(ctx->search_paths[i], path);
        if (is_dir(cand) && dir_has_c(cand)) return cand;
        free(cand);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Module graph, minimal version selection, and fakecc.sum             */
/* ------------------------------------------------------------------ */

/* Small growable string vector (relative file names, hashes to verify). */
typedef struct {
    char **items;
    size_t n;
    size_t cap;
} StrVec;

static void strvec_push(StrVec *v, const char *s) {
    if (v->n >= v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, v->cap * sizeof(char *));
    }
    v->items[v->n++] = xstrdup(s);
}

static void strvec_free(StrVec *v) {
    for (size_t i = 0; i < v->n; i++) free(v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}

/* One (module path, version) requirement discovered in the graph. */
typedef struct {
    char *mpath;
    char *version;              /* canonical, NULL for an unversioned import */
    char *raw_ref;              /* branch/tag/commit, resolved later */
    int done;                   /* already expanded into the graph */
} ModReq;

typedef struct {
    ModReq *items;
    size_t n;
    size_t cap;
} ReqVec;

static void reqvec_push_ref(ReqVec *v, const char *mpath, const char *raw);

static void reqvec_push(ReqVec *v, const char *mpath, const char *version) {
    if (!mpath || !mpath[0]) return;
    /* Deduplicate on the pair: the graph may mention a module many times. */
    for (size_t i = 0; i < v->n; i++) {
        if (strcmp(v->items[i].mpath, mpath) != 0) continue;
        if ((!v->items[i].version && !version)
            || (v->items[i].version && version
                && strcmp(v->items[i].version, version) == 0))
            return;
    }
    if (v->n >= v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, v->cap * sizeof(ModReq));
    }
    v->items[v->n].mpath = xstrdup(mpath);
    v->items[v->n].version = version ? xstrdup(version) : NULL;
    v->items[v->n].raw_ref = NULL;
    v->items[v->n].done = 0;
    v->n++;
}

/* Requirement expressed as a branch / tag / commit: the canonical version
 * is only known after asking git, so it is resolved inside the graph pass. */
static void reqvec_push_ref(ReqVec *v, const char *mpath, const char *raw) {
    if (!mpath || !mpath[0] || !raw || !raw[0]) return;
    for (size_t i = 0; i < v->n; i++) {
        if (strcmp(v->items[i].mpath, mpath) != 0) continue;
        if (v->items[i].raw_ref && strcmp(v->items[i].raw_ref, raw) == 0)
            return;
    }
    reqvec_push(v, mpath, NULL);
    if (v->n == 0) return;
    ModReq *r = &v->items[v->n - 1];
    if (strcmp(r->mpath, mpath) != 0) return;   /* deduped on path already */
    free(r->version);
    r->version = NULL;
    r->raw_ref = xstrdup(raw);
}

static void reqvec_free(ReqVec *v) {
    for (size_t i = 0; i < v->n; i++) {
        free(v->items[i].mpath);
        free(v->items[i].version);
        free(v->items[i].raw_ref);
    }
    free(v->items);
    memset(v, 0, sizeof(*v));
}

/* Read a whole file without dying on failure. */
static char *read_file_soft(const char *path, size_t *len_out) {
    *len_out = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = xmalloc((size_t)sz + 1);
    size_t n = fread(buf, 1, (size_t)sz, f);
    buf[n] = '\0';
    fclose(f);
    *len_out = n;
    return buf;
}

/* Every regular file below `dir`, as sorted relative paths ("/" separated).
 * .git and fakecc.sum are skipped: neither is module content. */
static void collect_module_files(const char *dir, const char *rel,
                                 StrVec *out, int depth) {
    if (depth > 24) return;
    void *d = pkg_dir_open(dir);
    if (!d) return;
    const char *name;
    while ((name = pkg_dir_next(d)) != NULL) {
        if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (strcmp(name, ".git") == 0 || strcmp(name, "fakecc.sum") == 0)
            continue;
        char *full = path_join(dir, name);
        char *r = rel[0] ? path_join(rel, name) : xstrdup(name);
        if (is_dir(full) && depth > 0 && dir_has_modfile(full)) {
            free(full);          /* nested modules are separate modules */
            free(r);
            continue;
        }
        if (is_dir(full)) collect_module_files(full, r, out, depth + 1);
        else strvec_push(out, r);
        free(full);
        free(r);
    }
    pkg_dir_close(d);
}

/* SHA-256 over (relative name, NUL, content) for every file, in sorted
 * order.  Deterministic across hosts and readdir() orders. */
static char *module_content_hash(const char *dir) {
    static const char *hexd = "0123456789abcdef";
    StrVec files;
    memset(&files, 0, sizeof(files));
    collect_module_files(dir, "", &files, 0);
    for (size_t i = 1; i < files.n; i++) {
        char *key = files.items[i];
        size_t j = i;
        while (j > 0 && strcmp(files.items[j - 1], key) > 0) {
            files.items[j] = files.items[j - 1];
            j--;
        }
        files.items[j] = key;
    }
    SHA256Ctx h;
    sha256_init(&h);
    for (size_t i = 0; i < files.n; i++) {
        char *full = path_join(dir, files.items[i]);
        size_t n = 0;
        char *data = read_file_soft(full, &n);
        if (data) {
            sha256_update(&h, files.items[i], strlen(files.items[i]));
            sha256_update(&h, "", 1);
            sha256_update(&h, data, n);
            free(data);
        }
        free(full);
    }
    unsigned char dg[SHA256_DIGEST_LEN];
    sha256_final(&h, dg);
    char *out = xmalloc(3 + SHA256_DIGEST_LEN * 2 + 1);
    memcpy(out, "h1:", 3);
    for (int i = 0; i < SHA256_DIGEST_LEN; i++) {
        out[3 + (size_t)i * 2] = hexd[dg[i] >> 4];
        out[3 + (size_t)i * 2 + 1] = hexd[dg[i] & 15];
    }
    out[3 + SHA256_DIGEST_LEN * 2] = '\0';
    strvec_free(&files);
    return out;
}

typedef struct {
    char *path;
    char *version;
    char *hash;
} SumEntry;

typedef struct {
    SumEntry *items;
    size_t n;
    size_t cap;
} SumTable;

static void sum_table_free(SumTable *t) {
    for (size_t i = 0; i < t->n; i++) {
        free(t->items[i].path);
        free(t->items[i].version);
        free(t->items[i].hash);
    }
    free(t->items);
    memset(t, 0, sizeof(*t));
}

static void sum_table_add(SumTable *t, const char *path, const char *version,
                          const char *hash) {
    if (t->n >= t->cap) {
        t->cap = t->cap ? t->cap * 2 : 16;
        t->items = xrealloc(t->items, t->cap * sizeof(SumEntry));
    }
    t->items[t->n].path = xstrdup(path);
    t->items[t->n].version = xstrdup(version);
    t->items[t->n].hash = xstrdup(hash);
    t->n++;
}

/* fakecc.sum lines are "<module> <version> h1:<hex>"; comments and blank
 * lines are ignored, so the file stays hand-editable. */
static int sum_table_load(const char *path, SumTable *t) {
    size_t n = 0;
    char *buf = read_file_soft(path, &n);
    if (!buf) return -1;
    char *p = buf;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = '\0'; p = nl + 1; }
        else p += strlen(p);
        while (*line == ' ' || *line == '\t' || *line == '\r') line++;
        if (!*line || *line == '#') continue;
        char *w[3];
        int nw = 0;
        char *q = line;
        while (*q && nw < 3) {
            while (*q == ' ' || *q == '\t' || *q == '\r') q++;
            if (!*q) break;
            w[nw++] = q;
            while (*q && *q != ' ' && *q != '\t' && *q != '\r') q++;
            if (*q) *q++ = '\0';
        }
        if (nw == 3) sum_table_add(t, w[0], w[1], w[2]);
    }
    free(buf);
    return 0;
}

static const char *sum_table_find(const SumTable *t, const char *path,
                                  const char *version) {
    for (size_t i = 0; i < t->n; i++)
        if (strcmp(t->items[i].path, path) == 0
            && strcmp(t->items[i].version, version) == 0)
            return t->items[i].hash;
    return NULL;
}

#ifndef FAKECC_SELFHOST
static void sum_file_append(const char *sum_path, const SumTable *t) {
    if (!sum_path || t->n == 0) return;
    FILE *f = fopen(sum_path, "a");
    if (!f) return;
    for (size_t i = 0; i < t->n; i++)
        fprintf(f, "%s %s %s\n", t->items[i].path, t->items[i].version,
                t->items[i].hash);
    fclose(f);
}
#endif

/* Map an import path to the module that provides it: the longest matching
 * replace/require rule, else host/owner/repo with an optional /vN suffix.
 * Returns NULL for short legacy names ("runtime", "math"), which are never
 * module-qualified. */
static char *module_path_of(const PkgContext *ctx, const char *ipath) {
    const ModRule *r = find_rule(ctx, ipath);
    if (r) return xstrdup(r->path);
    const char *s1 = strchr(ipath, '/');
    if (!s1) return NULL;
    const char *s2 = strchr(s1 + 1, '/');
    if (!s2) {
        /* host/repo is a legal two-segment module path. */
        return is_remote_path(ipath) ? xstrdup(ipath) : NULL;
    }
    const char *s3 = strchr(s2 + 1, '/');
    if (!s3) return xstrdup(ipath);
    const char *s4 = strchr(s3 + 1, '/');
    const char *four_end = s4 ? s4 : ipath + strlen(ipath);
    char *four = substr_n(ipath, (size_t)(four_end - ipath));
    if (pkg_module_major(four) >= 2) return four;   /* host/owner/repo/vN */
    free(four);
    return substr_n(ipath, (size_t)(s3 - ipath));
}

/* Strip the quotes from a string token and undo the common escapes. */
static char *decode_string_token(const char *text) {
    size_t n = strlen(text);
    const char *s = text;
    if (n >= 1 && s[0] == '"') { s++; n--; }
    if (n >= 1 && s[n - 1] == '"') n--;
    char *out = xmalloc(n + 1);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            i++;
            if (s[i] == 'n') out[k++] = '\n';
            else if (s[i] == 't') out[k++] = '\t';
            else if (s[i] == 'r') out[k++] = '\r';
            else out[k++] = s[i];
        } else {
            out[k++] = s[i];
        }
    }
    out[k] = '\0';
    return out;
}

/* "host/owner/repo@v1.2.3" -> path, version.  Only a trailing @ on the
 * final segment counts, matching the parser. */
static void split_import_ref(const char *raw, char **path, char **ref) {
    const char *at = strrchr(raw, '@');
    if (at && at != raw && strchr(at, '/') == NULL) {
        *path = substr_n(raw, (size_t)(at - raw));
        *ref = xstrdup(at + 1);
    } else {
        *path = xstrdup(raw);
        *ref = NULL;
    }
}

/* 1 when ipath names the main module itself or one of its subpackages
 * (`module example.com/me/app` -> example.com/me/app/util). */
static int in_main_module(const PkgContext *ctx, const char *ipath) {
    if (!ctx->module_path || !ctx->mod_dir) return 0;
    size_t n = strlen(ctx->module_path);
    return strncmp(ipath, ctx->module_path, n) == 0
        && (ipath[n] == '\0' || ipath[n] == '/');
}

/* Add every import found in one .c file to the graph. */
static void scan_file_imports(PkgContext *ctx, const char *path, ReqVec *q) {
    size_t n = 0;
    char *src = read_file_soft(path, &n);
    if (!src) return;
    TokenArray toks;
    token_array_init(&toks);
    if (lex(src, path, &toks) == FAKECC_OK) {
        for (size_t i = 0; i + 1 < toks.len; i++) {
            if (toks.data[i].kind != TK_KW_IMPORT) continue;
            size_t j = i + 1;
            const char *lit = NULL;
            if (j < toks.len && toks.data[j].kind == TK_STRING_LITERAL)
                lit = toks.data[j].text;
            else if (j + 1 < toks.len && toks.data[j].kind == TK_IDENT
                     && toks.data[j + 1].kind == TK_STRING_LITERAL)
                lit = toks.data[j + 1].text;
            if (!lit) continue;
            char *raw = decode_string_token(lit);
            char *ipath = NULL, *ref = NULL;
            split_import_ref(raw, &ipath, &ref);
            /* Imports inside the main module are not requirements: they
             * resolve below ctx->mod_dir and the module itself is already
             * in the build list.  Skipping here also keeps the path
             * heuristic below from guessing a module for a subpackage. */
            if (in_main_module(ctx, ipath)) {
                if (ref) {
                    char *v = pkg_version_normalize(ref);
                    if (!v) {
                        die_at(path, toks.data[i].loc.line,
                               toks.data[i].loc.col,
                               "import ref '%s' is not a semantic version",
                               ref);
                        free(ipath);
                        free(ref);
                        free(raw);
                        break;
                    }
                    free(v);
                }
                free(ipath);
                free(ref);
                free(raw);
                continue;
            }
            char *mpath = module_path_of(ctx, ipath);
            if (mpath) {
                char *ver = NULL;
                if (ref) {
                    ver = pkg_version_normalize(ref);
                    if (!ver && is_remote_path(mpath)) {
                        /* A branch or commit: git turns it into a
                         * pseudo-version during the graph pass. */
                        reqvec_push_ref(q, mpath, ref);
                        free(mpath);
                        free(ipath);
                        free(ref);
                        free(raw);
                        continue;
                    }
                    if (!ver) {
                        die_at(path, toks.data[i].loc.line, toks.data[i].loc.col,
                               "import ref '%s' is not a semantic version "
                               "(module graph needs an orderable version)",
                               ref);
                    }
                }
                reqvec_push(q, mpath, ver);
                free(ver);
                free(mpath);
            }
            free(ipath);
            free(ref);
            free(raw);
        }
    }
    token_array_free(&toks);
    free(src);
}

/* Recursively scan a module's sources for imports.  Reading only .c files
 * keeps this cheap; the module file supplies the rest. */
static void scan_dir_imports(PkgContext *ctx, const char *dir, ReqVec *q,
                             int depth, int max_depth) {
    if (depth > max_depth) return;
    size_t nsrc = 0;
    char **names = pkg_list_sources(dir, &nsrc);
    for (size_t i = 0; i < nsrc; i++) {
        char *full = path_join(dir, names[i]);
        scan_file_imports(ctx, full, q);
        free(full);
        free(names[i]);
    }
    free(names);
    void *d = pkg_dir_open(dir);
    if (!d) return;
    const char *name;
    while ((name = pkg_dir_next(d)) != NULL) {
        if (!name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        if (strcmp(name, ".git") == 0) continue;
        char *full = path_join(dir, name);
        if (is_dir(full) && dir_has_modfile(full)) {
            free(full);          /* a nested module: not this module's tree */
            continue;
        }
        if (is_dir(full)) scan_dir_imports(ctx, full, q, depth + 1, max_depth);
        free(full);
    }
    pkg_dir_close(d);
}

/* Read a dependency's own fakecc.mod and add its requires.  Per Go's rules,
 * a dependency's replace/exclude directives are ignored: only the main
 * module may redirect or exclude anything. */
/* Collect the requirements of a downloaded module.  `expect_path` is the
 * module path the build list selected it for: Go rejects a module whose
 * go.mod declares a different path, because the sources then do not
 * correspond to the import path they were resolved under. */
static int read_dependency_mod(PkgContext *ctx, const char *dir,
                               const char *expect_path, ReqVec *q) {
    (void)ctx;
    char *path = path_join(dir, "fakecc.mod");
    size_t n = 0;
    char *buf = read_file_soft(path, &n);
    free(path);
    if (!buf) return 0;
    int bad = 0;
    char *p = buf;
    int in_require = 0;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = '\0'; p = nl + 1; }
        else p += strlen(p);
        char *comment = strstr(line, "//");
        if (comment) *comment = '\0';
        char *w[4];
        int nw = 0;
        char *t = line;
        while (*t && nw < 4) {
            while (*t == ' ' || *t == '\t' || *t == '\r') t++;
            if (!*t) break;
            w[nw++] = t;
            while (*t && *t != ' ' && *t != '\t' && *t != '\r') t++;
            if (*t) *t++ = '\0';
        }
        if (nw == 0) continue;
        if (strcmp(w[0], "module") == 0 && nw >= 2) {
            if (expect_path && strcmp(w[1], expect_path) != 0) {
                die_at(NULL, 0, 0,
                       "module at '%s' declares its path as '%s', but it was "
                       "required as '%s'", dir, w[1], expect_path);
                bad = 1;
                break;
            }
            continue;
        }
        int is_req = in_require;
        if (in_require && strcmp(w[0], ")") == 0) { in_require = 0; continue; }
        if (strcmp(w[0], "require") == 0) {
            if (nw >= 2 && strcmp(w[1], "(") == 0) { in_require = 1; continue; }
            is_req = 1;
        }
        if (!is_req) continue;
        const char *rp = in_require ? w[0] : (nw >= 2 ? w[1] : NULL);
        const char *rv = in_require ? (nw >= 2 ? w[1] : NULL)
                                    : (nw >= 3 ? w[2] : NULL);
        if (!rp) continue;
        char *ver = rv ? pkg_version_normalize(rv) : NULL;
        if (rv && !ver) {
            die_at(NULL, 0, 0,
                   "dependency '%s' requires '%s', which is not a semantic version",
                   dir, rv);
            bad = 1;
            break;
        }
        reqvec_push(q, rp, ver);
        free(ver);
    }
    free(buf);
    return bad;
}

/* Directory that holds one (module, version) cache entry. */
static char *cache_entry_dir(PkgContext *ctx, const char *mpath,
                             const char *version) {
    char *root = cache_root(ctx);
    char *esc = escape_module_path(mpath);
    const char *verkey = version ? version : "HEAD";
    size_t need = strlen(root) + strlen(esc) + strlen(verkey) + 8;
    char *p = xmalloc(need);
    snprintf(p, need, "%s/%s@%s", root, esc, verkey);
    free(root);
    free(esc);
    return p;
}

#ifndef FAKECC_SELFHOST
/* Path of the recorded checksum for one cached module.  Kept outside the
 * module tree so the tree stays byte-identical to the download. */
static char *cache_hash_path(PkgContext *ctx, const char *mpath,
                             const char *version) {
    char *root = cache_root(ctx);
    char *esc = escape_module_path(mpath);
    const char *verkey = version ? version : "HEAD";
    size_t need = strlen(root) + strlen(esc) + strlen(verkey) + 16;
    char *p = xmalloc(need);
    snprintf(p, need, "%s/.hash/%s@%s", root, esc, verkey);
    free(root);
    free(esc);
    return p;
}

/* Verify a cached module against its recorded checksum, recording it on
 * first use.  A mismatch means the cache was edited or corrupted: the
 * build must not silently use different bytes than the ones pinned. */
static void cache_check_hash(PkgContext *ctx, const char *mpath,
                            const char *version, const char *hash) {
    char *hp = cache_hash_path(ctx, mpath, version);
    size_t n = 0;
    char *known = read_file_soft(hp, &n);
    if (known) {
        while (n > 0 && (known[n - 1] == '\n' || known[n - 1] == '\r'
                         || known[n - 1] == ' '))
            known[--n] = '\0';
        int same = (n > 0 && strcmp(known, hash) == 0);
        free(known);
        if (!same) {
            die_at(NULL, 0, 0,
                   "module cache entry for %s@%s does not match its recorded "
                   "checksum (%s); delete the cache entry to refetch",
                   mpath, version ? version : "HEAD", hp);
            free(hp);
            return;
        }
        free(hp);
        return;
    }
    ensure_dirs(hp);
    FILE *f = fopen(hp, "wb");
    if (f) {
        fprintf(f, "%s\n", hash);
        fclose(f);
    }
    free(hp);
}

#endif   /* !FAKECC_SELFHOST: cache checksum files need a writable fs */

/* ---- branch / commit pins ------------------------------------------ */

static char *find_latest_version(PkgContext *ctx, const char *mpath);

/* Civil date from Unix seconds (Howard Hinnant's algorithm), formatted as
 * the YYYYMMDDHHMMSS stamp a pseudo-version carries. */
static void epoch_to_utc(unsigned long long t, char out[32]) {
    unsigned long long days = t / 86400ULL;
    unsigned long long rem = t % 86400ULL;
    int hh = (int)(rem / 3600ULL);
    int mm = (int)((rem % 3600ULL) / 60ULL);
    int ss = (int)(rem % 60ULL);
    long long z = (long long)days + 719468LL;
    long long era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    unsigned long long doe = (unsigned long long)(z - era * 146097LL);
    unsigned long long yoe = (doe - doe / 1460ULL + doe / 36524ULL
                              - doe / 146096ULL) / 365ULL;
    long long y = (long long)yoe + era * 400LL;
    unsigned long long doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
    unsigned long long mp = (5ULL * doy + 2ULL) / 153ULL;
    unsigned long long d = doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL;
    unsigned long long m = mp < 10ULL ? mp + 3ULL : mp - 9ULL;
    if (m <= 2ULL) y++;
    snprintf(out, 32, "%04d%02d%02d%02d%02d%02d", (int)y, (int)m,
             (int)d, hh, mm, ss);
}

/* "v1.2.4-0.20240102030405-abcdef123456" for a commit after v1.2.3; a
 * commit with no release behind it gets the "v0.0.0-<stamp>-<sha>" form. */
static char *pseudo_version_of(const char *base, const char *sha,
                               unsigned long long secs) {
    char ts[32];
    char shortsha[13];
    epoch_to_utc(secs, ts);
    for (int i = 0; i < 12; i++)
        shortsha[i] = sha[i] ? sha[i] : '0';
    shortsha[12] = '\0';
    size_t need = strlen(ts) + sizeof(shortsha) + 64;
    char *v = xmalloc(need);
    PkgVersion b;
    if (base && pkg_version_parse(base, &b) == 0 && !b.incompatible) {
        snprintf(v, need, "v%llu.%llu.%llu-0.%s-%s", b.major, b.minor,
                 b.patch + 1ULL, ts, shortsha);
        pkg_version_free(&b);
    } else {
        snprintf(v, need, "v0.0.0-%s-%s", ts, shortsha);
    }
    return v;
}

/* Path of the ref -> pseudo-version memo, so offline builds keep working. */
static char *refs_map_path(PkgContext *ctx, const char *repo, const char *ref) {
    char *root = cache_root(ctx);
    char *esc_repo = escape_module_path(repo);
    char *esc_ref = escape_module_path(ref);
    size_t need = strlen(root) + strlen(esc_repo) + strlen(esc_ref) + 16;
    char *p = xmalloc(need);
    snprintf(p, need, "%s/.refs/%s@%s", root, esc_repo, esc_ref);
    free(root);
    free(esc_repo);
    free(esc_ref);
    return p;
}

#ifndef FAKECC_SELFHOST
/* First line of a git query run inside `dir`, or NULL. */
static char *git_capture(const char *dir, const char *args,
                         const char *scratch) {
    size_t n = strlen(dir) * 2 + strlen(args) + strlen(scratch) + 64;
    char *cmd = xmalloc(n);
#ifdef _WIN32
    snprintf(cmd, n, "git -C \"%s\" %s > \"%s\" 2>nul", dir, args, scratch);
#else
    snprintf(cmd, n, "git -C \"%s\" %s > \"%s\" 2>/dev/null", dir, args, scratch);
#endif
    int rc = system(cmd);
    free(cmd);
    if (rc != 0) return NULL;
    size_t len = 0;
    char *out = read_file_soft(scratch, &len);
    if (!out) return NULL;
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r'
                       || out[len - 1] == ' '))
        out[--len] = '\0';
    if (len == 0) { free(out); return NULL; }
    return out;
}
#endif

/* Turn a branch / tag / commit into the pseudo-version that pins it, and
 * place the checkout where the normal cache lookup will find it. */
static char *version_from_ref(PkgContext *ctx, const char *mpath,
                              const char *ref, SourceLoc loc) {
    char *repo = module_repo_root(mpath);
    char *map = refs_map_path(ctx, repo, ref);
    size_t n = 0;
    char *known = read_file_soft(map, &n);
    if (known) {
        while (n > 0 && (known[n - 1] == '\n' || known[n - 1] == '\r'))
            known[--n] = '\0';
        PkgVersion v;
        int ok = n > 0 && pkg_version_parse(known, &v) == 0;
        if (ok) {
            pkg_version_free(&v);
            char *entry = cache_entry_dir(ctx, mpath, known);
            int present = is_dir(entry);
            free(entry);
            if (present) { free(map); free(repo); return known; }
        }
        free(known);
    }
#ifdef FAKECC_SELFHOST
    free(map);
    free(repo);
    die_at(loc.file, loc.line, loc.col,
           "cannot resolve ref '%s' for '%s': the self-hosted compiler never "
           "fetches; pin a semantic version", ref, mpath);
    return NULL;
#else
    if (ctx->offline || !ctx->allow_remote) {
        free(map);
        free(repo);
        die_at(loc.file, loc.line, loc.col,
               "cannot resolve ref '%s' for '%s' while offline; pin a "
               "semantic version or build once with network access",
               ref, mpath);
        return NULL;
    }
    const char *s1 = strchr(repo, '/');
    if (!s1) {
        die_at(loc.file, loc.line, loc.col, "invalid module path '%s'", mpath);
        free(map);
        free(repo);
        return NULL;
    }
    char *host = substr_n(repo, (size_t)(s1 - repo));
    char *root = cache_root(ctx);
    char *esc = escape_module_path(mpath);
    char *esc_ref = escape_module_path(ref);
    size_t sn = strlen(root) + strlen(esc) + strlen(esc_ref) + 32;
    char *staging = xmalloc(sn);
    for (int i = 0; i < 100; i++) {
        if (i == 0)
            snprintf(staging, sn, "%s/.staging/%s@%s", root, esc, esc_ref);
        else
            snprintf(staging, sn, "%s/.staging/%s@%s.%d", root, esc, esc_ref, i);
        if (!is_dir(staging)) break;
    }
    fprintf(stderr, "fakecc: resolving %s@%s\n", repo, ref);
    int ok = fetch_repo(host, s1 + 1, ref, staging, loc);
    if (!ok) {
        die_at(loc.file, loc.line, loc.col,
               "cannot resolve ref '%s' for module '%s' (git clone failed)",
               ref, mpath);
        free(host); free(root); free(esc); free(esc_ref); free(staging);
        free(map); free(repo);
        return NULL;
    }
    size_t qn = strlen(staging) + 32;
    char *scratch = xmalloc(qn);
    snprintf(scratch, qn, "%s.query", staging);
    char *sha = git_capture(staging, "rev-parse HEAD", scratch);
    char *secs = git_capture(staging, "log -1 --format=%ct", scratch);
    unsigned long long t = 0;
    if (secs) {
        for (const char *q = secs; *q >= '0' && *q <= '9'; q++)
            t = t * 10ULL + (unsigned long long)(*q - '0');
    }
    char *base = find_latest_version(ctx, mpath);
    char *pseudo = (sha && secs && t)
                 ? pseudo_version_of(base, sha, t) : NULL;
    free(base);
    free(sha);
    free(secs);
    free(host);
    free(scratch);
    if (!pseudo) {
        die_at(loc.file, loc.line, loc.col,
               "cannot determine the commit of ref '%s' for module '%s'",
               ref, mpath);
        free(root); free(esc); free(esc_ref); free(staging);
        free(repo); free(map);
        return NULL;
    }
    char *entry = cache_entry_dir(ctx, mpath, pseudo);
    ensure_dirs(entry);
    if (rename(staging, entry) != 0) {
        die_at(loc.file, loc.line, loc.col,
               "cannot move the checkout of '%s@%s' into the module cache (%s)",
               mpath, ref, entry);
        free(pseudo);
        pseudo = NULL;
    } else {
        ensure_dirs(map);
        FILE *mf = fopen(map, "wb");
        if (mf) {
            fprintf(mf, "%s\n", pseudo);
            fclose(mf);
        }
        fprintf(stderr, "fakecc: %s@%s -> %s\n", mpath, ref, pseudo);
    }
    free(root);
    free(esc);
    free(esc_ref);
    free(staging);
    free(entry);
    free(repo);
    free(map);
    return pseudo;
#endif
}

/* Resolve one module version to a directory: replace rule, local search
 * path, module cache, then a shallow clone.  *remote_out is 0 for local
 * trees (replace / working copy), whose bytes are not checksummed: Go does
 * not record replaced directories in go.sum either. */
static char *locate_module_dir(PkgContext *ctx, const char *mpath,
                               const char *version, SourceLoc loc,
                               int *remote_out) {
    *remote_out = 0;
    const ModRule *rule = find_rule(ctx, mpath);
    if (rule && rule->replace) {
        const char *rest = mpath + strlen(rule->path);
        if (*rest == '/') rest++;
        char *d = *rest ? path_join(rule->replace, rest)
                        : xstrdup(rule->replace);
        if (is_dir(d)) return d;
        free(d);
        die_at(loc.file, loc.line, loc.col,
               "replacement directory for '%s' does not exist", mpath);
        return NULL;
    }
    /* A working copy under a search root wins over any download. */
    for (int i = 0; i < ctx->npaths; i++) {
        char *cand = path_join(ctx->search_paths[i], mpath);
        if (is_dir(cand)) return cand;
        free(cand);
    }
    char *repo = module_repo_root(mpath);
    char *sub = module_subdir(mpath);
    const char *verkey = version ? version : "HEAD";
    /* Versioned working copies: <root>/<repo>@<Version>[/<subdir>]. */
    for (int i = 0; i < ctx->npaths; i++) {
        size_t need = strlen(ctx->search_paths[i]) + strlen(repo)
                    + strlen(sub) + strlen(verkey) + 8;
        char *cand = xmalloc(need);
        snprintf(cand, need, "%s/%s@%s%s%s", ctx->search_paths[i], repo, verkey,
                 sub[0] ? "/" : "", sub);
        if (is_dir(cand)) { free(repo); free(sub); return cand; }
        free(cand);
    }
    if (!is_remote_path(repo)) {
        free(repo);
        free(sub);
        return NULL;
    }
    *remote_out = 1;

    /* One cache entry per (module, version); a subdirectory module keeps the
     * repository clone there and exposes only its own subtree, so the
     * recorded checksum covers the module and not its siblings. */
    char *root = cache_root(ctx);
    char *key = cache_entry_dir(ctx, mpath, version);
    char *mod_dir = sub[0] ? path_join(key, sub) : xstrdup(key);
    if (is_dir(key)) {
        free(root);
        free(repo);
        free(sub);
        free(key);
        return mod_dir;
    }
#ifdef FAKECC_SELFHOST
    die_at(loc.file, loc.line, loc.col,
           "module '%s@%s' is not in the module cache (%s); the self-hosted "
           "compiler cannot fetch it", mpath, verkey, root);
    free(root);
    free(key);
    free(mod_dir);
    free(repo);
    free(sub);
    return NULL;
#else
    if (ctx->offline || !ctx->allow_remote) {
        die_at(loc.file, loc.line, loc.col,
               "module '%s@%s' is not cached and network fetching is disabled",
               mpath, verkey);
        free(root);
        free(key);
        free(mod_dir);
        free(repo);
        free(sub);
        return NULL;
    }
    const char *s1 = strchr(repo, '/');
    if (!s1) {
        die_at(loc.file, loc.line, loc.col, "invalid module path '%s'", mpath);
        free(root); free(key); free(mod_dir); free(repo); free(sub);
        return NULL;
    }
    char *host = substr_n(repo, (size_t)(s1 - repo));
    char *tag = module_release_tag(mpath, verkey);
    fprintf(stderr, "fakecc: fetching %s@%s\n", repo, tag);
    int ok = fetch_repo(host, s1 + 1, tag, key, loc);
    free(host);
    free(root);
    free(repo);
    if (!ok || !is_dir(key)) {
        die_at(loc.file, loc.line, loc.col,
               "failed to fetch '%s@%s' (git clone of '%s' at tag '%s' failed)",
               mpath, verkey, mpath, tag);
        free(tag);
        free(key);
        free(mod_dir);
        free(sub);
        return NULL;
    }
    if (!is_dir(mod_dir) || !dir_has_c(mod_dir)) {
        die_at(loc.file, loc.line, loc.col,
               "module '%s' is not at subdirectory '%s' of the repository "
               "(tag '%s' does not contain it)", mpath, sub, tag);
        free(tag);
        free(key);
        free(mod_dir);
        free(sub);
        return NULL;
    }
    free(tag);
    free(key);
    free(sub);
    return mod_dir;
#endif
}

/* One selected module per path; a later, higher requirement replaces it. */
typedef struct {
    char *path;
    char *version;
    char *dir;
    char *sum;
} Cand;

static int version_outranks(const char *a, const char *b) {
    if (!a) return 0;
    if (!b) return 1;
    PkgVersion va, vb;
    if (pkg_version_parse(a, &va) != 0) return 0;
    if (pkg_version_parse(b, &vb) != 0) return 0;
    int c = pkg_version_cmp(&va, &vb);
    pkg_version_free(&va);
    pkg_version_free(&vb);
    return c > 0;
}

static void cand_add(Cand **arr, size_t *n, size_t *cap, const char *path,
                     const char *version, char *dir, char *sum) {
    for (size_t i = 0; i < *n; i++) {
        if (strcmp((*arr)[i].path, path) != 0) continue;
        if (version_outranks(version, (*arr)[i].version)) {
            free((*arr)[i].version);
            free((*arr)[i].dir);
            free((*arr)[i].sum);
            (*arr)[i].version = version ? xstrdup(version) : NULL;
            (*arr)[i].dir = dir;
            (*arr)[i].sum = sum;
        } else {
            free(dir);
            free(sum);
        }
        return;
    }
    if (*n >= *cap) {
        *cap = *cap ? *cap * 2 : 8;
        *arr = xrealloc(*arr, *cap * sizeof(Cand));
    }
    (*arr)[*n].path = xstrdup(path);
    (*arr)[*n].version = version ? xstrdup(version) : NULL;
    (*arr)[*n].dir = dir;
    (*arr)[*n].sum = sum;
    (*n)++;
}

static int cand_find(const Cand *arr, size_t n, const char *path) {
    for (size_t i = 0; i < n; i++)
        if (strcmp(arr[i].path, path) == 0) return 1;
    return 0;
}

/* 1 when this exact "path@version" was already expanded. */
static int seen_has(const PkgContext *ctx, const char *key) {
    for (size_t i = 0; i < ctx->nseen; i++)
        if (strcmp(ctx->seen_reqs[i], key) == 0) return 1;
    return 0;
}

static void seen_add(PkgContext *ctx, const char *key) {
    if (ctx->nseen >= ctx->cap_seen) {
        ctx->cap_seen = ctx->cap_seen ? ctx->cap_seen * 2 : 16;
        ctx->seen_reqs = xrealloc(ctx->seen_reqs,
                                  ctx->cap_seen * sizeof(char *));
    }
    ctx->seen_reqs[ctx->nseen++] = xstrdup(key);
}

int pkg_ctx_resolve_modules(PkgContext *ctx, const char *const *files,
                            int nfiles) {
    if (!ctx || ctx->mod_resolved) return 0;
    ReqVec q;
    memset(&q, 0, sizeof(q));

    /* Seeds: the main module's requires, then the imports of the files
     * actually being compiled.  Only the module directory is scanned
     * recursively; a scratch directory full of unrelated sources must not
     * drag their imports into this build. */
    for (size_t i = 0; i < ctx->nrules; i++) {
        ModRule *r = &ctx->rules[i];
        if (r->is_exclude || r->is_retract) continue;
        char *v = NULL;
        if (r->ref) {
            v = pkg_version_normalize(r->ref);
            if (!v) {
                die_at(NULL, 0, 0,
                       "fakecc.mod requires '%s %s', which is not a semantic version",
                       r->path, r->ref);
                reqvec_free(&q);
                return FAKECC_ERR;
            }
        }
        reqvec_push(&q, r->path, v);
        free(v);
    }
    for (int i = 0; i < nfiles; i++) scan_file_imports(ctx, files[i], &q);
    /* Module maintenance (`fakecc mod tidy`) has no source inputs and must
     * see the whole module; a normal build only follows the files given on
     * the command line, exactly like `go build`. */
    if (ctx->mod_scan_dir && ctx->mod_dir)
        scan_dir_imports(ctx, ctx->mod_dir, &q, 0, 24);
    if (fakecc_had_error()) { reqvec_free(&q); return FAKECC_ERR; }

    SumTable sums;
    memset(&sums, 0, sizeof(sums));
    if (ctx->sum_path) sum_table_load(ctx->sum_path, &sums);
    SumTable pending;                 /* entries missing from fakecc.sum */
    memset(&pending, 0, sizeof(pending));

    Cand *cands = NULL;
    size_t ncand = 0, capcand = 0;
    int mod_err = 0;

    /* Breadth-first over (module, version): every mentioned version is
     * expanded, which is what Go's unpruned module graph does.  The final
     * build list keeps the maximum version required for each path. */
    while (!fakecc_had_error()) {
        /* Versioned requirements go first: an unversioned import may be
         * satisfied by a version some dependency requires, and expanding it
         * as HEAD before that version is known would select the wrong tree. */
        size_t pick = (size_t)-1;
        size_t null_pick = (size_t)-1;
        for (size_t qi = 0; qi < q.n; qi++) {
            if (q.items[qi].done) continue;
            if (q.items[qi].version) { pick = qi; break; }
            if (null_pick == (size_t)-1) null_pick = qi;
        }
        if (pick == (size_t)-1) pick = null_pick;
        if (pick == (size_t)-1) break;
        q.items[pick].done = 1;

        char *mpath = q.items[pick].mpath;
        char *version = q.items[pick].version;
        /* A branch / tag / commit import becomes the pseudo-version that
         * pins its contents, so the rest of the graph stays ordered. */
        if (q.items[pick].raw_ref) {
            SourceLoc rl = {0};
            char *v = version_from_ref(ctx, mpath, q.items[pick].raw_ref, rl);
            if (!v) { mod_err = 1; break; }
            free(q.items[pick].raw_ref);
            q.items[pick].raw_ref = NULL;
            free(q.items[pick].version);
            q.items[pick].version = v;
            version = v;
        }
        /* An import without @ref takes the version the main module's
         * require pins; without one it stays unversioned (HEAD). */
        if (!version) {
            const ModRule *r = find_rule(ctx, mpath);
            if (r && r->ref) {
                version = pkg_version_normalize(r->ref);
                free(q.items[pick].version);
                q.items[pick].version = version;   /* the vector owns it */
            }
        }
        SourceLoc none = {0};
        if (version && !check_module_requirement(mpath, version, none)) {
            mod_err = 1;
            break;
        }
        if (mod_version_excluded(ctx, mpath, version)) continue;
        /* Covered by an already selected module: no HEAD download. */
        if (!version && cand_find(cands, ncand, mpath)) continue;
        size_t keyn = strlen(mpath) + (version ? strlen(version) : 4) + 2;
        char *key = xmalloc(keyn);
        snprintf(key, keyn, "%s@%s", mpath, version ? version : "HEAD");
        if (seen_has(ctx, key)) { free(key); continue; }
        seen_add(ctx, key);

        SourceLoc loc = {0};
        int remote = 0;
        char *dir = locate_module_dir(ctx, mpath, version, loc, &remote);
        free(key);
        if (!dir) {
            if (!fakecc_had_error())
                die_at(NULL, 0, 0, "module '%s' not found", mpath);
            break;
        }
        char *hash = NULL;
        if (remote) {
            hash = module_content_hash(dir);
#ifndef FAKECC_SELFHOST
            cache_check_hash(ctx, mpath, version, hash);
#endif
            if (fakecc_had_error()) { free(hash); free(dir); mod_err = 1; break; }
            const char *verkey = version ? version : "HEAD";
            const char *known = sum_table_find(&sums, mpath, verkey);
            if (known) {
                if (strcmp(known, hash) != 0) {
                    die_at(NULL, 0, 0,
                           "checksum mismatch for %s@%s: fakecc.sum records %s, "
                           "downloaded content is %s", mpath, verkey, known, hash);
                    free(hash);
                    free(dir);
                    break;
                }
            } else if (ctx->mod_readonly) {
                die_at(NULL, 0, 0,
                       "missing fakecc.sum entry for %s@%s; rerun without "
                       "--mod=readonly to record it", mpath, verkey);
                free(hash);
                free(dir);
                break;
            } else {
                sum_table_add(&pending, mpath, verkey, hash);
            }
        }
        cand_add(&cands, &ncand, &capcand, mpath, version, dir, hash);
        /* Scanning the module's sources lexes them, and the lexer clears the
         * global error state on entry, so a module-level error must be kept
         * in a local flag and turned into the return value at the end. */
        if (read_dependency_mod(ctx, dir, mpath, &q)) mod_err = 1;
        if (mod_err) break;
        scan_dir_imports(ctx, dir, &q, 0, 2);
    }

    if (!mod_err && !fakecc_had_error()) {
        /* The main module is its own build-list entry: subpackages of
         * `module X` resolve below ctx->mod_dir. */
        if (ctx->module_path && ctx->mod_dir)
            cand_add(&cands, &ncand, &capcand, ctx->module_path, NULL,
                     xstrdup(ctx->mod_dir), NULL);
        ctx->modules = xmalloc((ncand ? ncand : 1) * sizeof(PkgModule));
        for (size_t i = 0; i < ncand; i++) {
            ctx->modules[i].path = cands[i].path;
            ctx->modules[i].version = cands[i].version;
            ctx->modules[i].dir = cands[i].dir;
            ctx->modules[i].sum = cands[i].sum;
            ctx->modules[i].is_main =
                (ctx->module_path
                 && strcmp(cands[i].path, ctx->module_path) == 0);
            ctx->modules[i].indirect = 0;
            cands[i].path = NULL;
            cands[i].version = NULL;
            cands[i].dir = NULL;
            cands[i].sum = NULL;
        }
        ctx->nmodules = ncand;
        ctx->cap_modules = ncand;
        ctx->mod_resolved = 1;
    }

    for (size_t i = 0; i < ncand; i++) {
        free(cands[i].path);
        free(cands[i].version);
        free(cands[i].dir);
        free(cands[i].sum);
    }
    free(cands);
    reqvec_free(&q);
    sum_table_free(&sums);
#ifndef FAKECC_SELFHOST
    if (!ctx->mod_readonly && !fakecc_had_error())
        sum_file_append(ctx->sum_path, &pending);
#endif
    sum_table_free(&pending);
    return (mod_err || fakecc_had_error()) ? FAKECC_ERR : FAKECC_OK;
}

const PkgModule *pkg_find_module(const PkgContext *ctx, const char *mpath) {
    const PkgModule *best = NULL;
    size_t bestlen = 0;
    for (size_t i = 0; i < ctx->nmodules; i++) {
        const char *p = ctx->modules[i].path;
        size_t n = strlen(p);
        if (n >= bestlen && strncmp(mpath, p, n) == 0
            && (mpath[n] == '\0' || mpath[n] == '/')) {
            best = &ctx->modules[i];
            bestlen = n;
        }
    }
    return best;
}

static void loading_push(PkgContext *ctx, const char *name) {
    if (ctx->nloading >= ctx->cap_loading) {
        ctx->cap_loading = ctx->cap_loading ? ctx->cap_loading * 2 : 4;
        ctx->loading = xrealloc(ctx->loading, ctx->cap_loading * sizeof(char *));
    }
    ctx->loading[ctx->nloading++] = xstrdup(name);
}

static void loading_pop(PkgContext *ctx) {
    if (ctx->nloading == 0) return;
    free(ctx->loading[--ctx->nloading]);
}

static int loading_contains(const PkgContext *ctx, const char *name) {
    for (size_t i = 0; i < ctx->nloading; i++)
        if (strcmp(ctx->loading[i], name) == 0) return 1;
    return 0;
}

static void pkgs_push(PkgContext *ctx, Package *p) {
    if (ctx->npkgs >= ctx->cap_pkgs) {
        ctx->cap_pkgs = ctx->cap_pkgs ? ctx->cap_pkgs * 2 : 4;
        ctx->pkgs = xrealloc(ctx->pkgs, ctx->cap_pkgs * sizeof(Package *));
    }
    ctx->pkgs[ctx->npkgs++] = p;
}

/* Collect supported source basenames in dir, sorted. */
/* Does this file name belong to the target being built?
 *
 * A package may hold per-target variants of the same unit, named with the
 * OS and/or architecture as a suffix before the .c, Go-style:
 *
 *   flush.c              every target
 *   flush_linux.c        Linux only
 *   flush_darwin.c       Darwin only
 *   flush_arm64.c        arm64, whatever the OS
 *   flush_darwin_arm64.c Darwin arm64 only
 *
 * Exactly one variant of a given basename may match, and the more specific
 * name is the one that matches: the filter below is not a fallback chain,
 * so a package that lists both flush_darwin.c and flush_darwin_arm64.c would
 * include both.  Callers rely on that to keep the choice explicit.
 *
 * The dialect has no conditional compilation, so this is how a shared
 * runtime expresses "the va_list here is 8 bytes, there it is 24". */
static int c_file_matches_target(const char *name) {
    size_t n = strlen(name);
    int suffix = source_suffix_len(name);
    if (!suffix) return 0;

    const TargetDesc *t = target_current();
    /* Strip the .c and split the remaining underscores.  The last two
     * components may be an OS and/or an arch tag; anything else is part of
     * the unit's own name and never matches a tag. */
    static const char *const os_tags[] = { "linux", "darwin", "windows" };
    static const char *const arch_tags[] = { "amd64", "arm64" };

    size_t end = n - (size_t)suffix;   /* exclusive end of the stem */
    int want_os = t->os == TOS_LINUX ? 0
                : t->os == TOS_MACOS ? 1
                : t->os == TOS_WINDOWS ? 2 : -1;
    int want_arch = t->arch == TARGET_ARCH_X86_64 ? 0
                  : t->arch == TARGET_ARCH_ARM64 ? 1 : -1;

    /* At most two trailing tags; scan from the right. */
    for (int step = 0; step < 2; step++) {
        size_t i = end;
        while (i > 0 && name[i - 1] != '_') i--;
        if (i == 0 || i == end) break;         /* no underscore: stop */
        size_t tlen = end - i;
        const char *tag = name + i;
        int matched = 0;
        for (size_t k = 0; k < sizeof os_tags / sizeof *os_tags; k++)
            if (strlen(os_tags[k]) == tlen
                && memcmp(tag, os_tags[k], tlen) == 0) {
                /* k indexes the tag table; want_os was built from the same
                 * order, so the cast is just to keep -Wsign-compare quiet. */
                if (want_os < 0 || want_os != (int)k) return 0;  /* other OS */
                want_os = -1;                 /* consumed; must not repeat */
                matched = 1;
                break;
            }
        if (!matched) {
            for (size_t k = 0; k < sizeof arch_tags / sizeof *arch_tags; k++)
                if (strlen(arch_tags[k]) == tlen
                    && memcmp(tag, arch_tags[k], tlen) == 0) {
                    if (want_arch < 0 || want_arch != (int)k) return 0;
                    want_arch = -1;
                    matched = 1;
                    break;
                }
        }
        if (!matched) break;                  /* not a tag: part of the name */
        end = i - 1;                          /* also drop the underscore */
        if (end == 0) return 0;
    }
    /* An unrecognised target has no variants to pick, so a tagged file
     * cannot be right; an untagged one always is. */
    return 1;
}

static char **list_c_files(const char *dir, size_t *nout) {
    char **names = NULL;
    size_t n = 0, cap = 0;
    void *d = pkg_dir_open(dir);
    if (!d) {
        fprintf(stderr, "fakecc: cannot open package directory '%s'\n", dir);
        exit(1);
    }
    const char *name;
    while ((name = pkg_dir_next(d)) != NULL) {
        if (source_suffix_len(name) && c_file_matches_target(name)) {
            if (n >= cap) {
                cap = cap ? cap * 2 : 4;
                names = xrealloc(names, cap * sizeof(char *));
            }
            names[n++] = xstrdup(name);
        }
    }
    pkg_dir_close(d);
    /* Insertion sort — packages are tiny. */
    for (size_t i = 1; i < n; i++) {
        char *key = names[i];
        size_t j = i;
        while (j > 0 && strcmp(names[j - 1], key) > 0) {
            names[j] = names[j - 1];
            j--;
        }
        names[j] = key;
    }
    *nout = n;
    return names;
}

/* Fold one TU's non-static decls into the package export tables (first wins). */
static void add_tu_exports(Package *pkg, TranslationUnit *tu) {
    for (size_t i = 0; i < tu->functions.len; i++) {
        FunctionDecl *fn = &tu->functions.data[i];
        if (fn->is_static) continue;
        if (pkg_find_func(pkg, fn->name)) continue;
        pkg->funcs = xrealloc(pkg->funcs,
                              (pkg->nfuncs + 1) * sizeof(PkgFuncExport));
        PkgFuncExport *e = &pkg->funcs[pkg->nfuncs++];
        memset(e, 0, sizeof(*e));
        e->name = xstrdup(fn->name);
        e->ret_type = type_clone(fn->ret_type);
        e->arity = (int)fn->params.len;
        e->is_variadic = fn->is_variadic;
        e->is_extern = fn->is_extern;
        e->loc = fn->loc;
        e->tu = tu;
        if (e->arity > 0) {
            e->param_types = malloc(e->arity * sizeof(Type));
            if (!e->param_types) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
            e->param_cap = e->arity;
            for (int k = 0; k < e->arity; k++)
                e->param_types[k] = type_clone(fn->params.data[k].type);
        }
    }

    for (size_t i = 0; i < tu->globals.len; i++) {
        Stmt *s = &tu->globals.data[i];
        if (s->kind != ST_DECL) continue;
        if (s->u.decl.storage_class == 1) continue; /* static */
        if (pkg_find_global(pkg, s->u.decl.name)) continue;
        pkg->globals = xrealloc(pkg->globals,
                                (pkg->nglobals + 1) * sizeof(PkgGlobalExport));
        PkgGlobalExport *e = &pkg->globals[pkg->nglobals++];
        memset(e, 0, sizeof(*e));
        e->name = xstrdup(s->u.decl.name);
        e->type = type_clone(s->u.decl.type);
        e->is_extern = (s->u.decl.storage_class == 2);
        e->loc = s->loc;
        e->tu = tu;
    }

    /* Skip compiler-injected va_list / __va_list_tag — every TU has its own
     * copy from tu_init. */
    for (size_t i = 0; i < tu->typedefs.len; i++) {
        TypedefEntry *te = &tu->typedefs.data[i];
        if (strcmp(te->name, "va_list") == 0) continue;
        if (!typedef_registry_find(&pkg->typedefs, te->name))
            typedef_registry_add(&pkg->typedefs, te->name, type_clone(te->type));
    }
    for (size_t i = 0; i < tu->structs.len; i++) {
        StructDef *sd = &tu->structs.data[i];
        if (strcmp(sd->tag, "__va_list_tag") == 0) continue;
        if (sd->tag && strncmp(sd->tag, "__anon_", 7) == 0) continue;
        if (!struct_registry_find(&pkg->structs, sd->tag))
            pkg_clone_struct_into(&pkg->structs, sd);
    }
    /* Tagged enums keep their tag so `enum pkg.Tag` / `pkg_find_enum` work.
     * Anonymous enums (`enum { A = 1 }`, stored as `__anon_N`) still export
     * their constants — `pkg.A` looks them up by name, not tag.  Two files
     * both using `__anon_0` must not drop the second file's constants.
     *
     * Store the bucket by index: enum_registry_add may realloc pkg->enums.data
     * when later tagged enums are inserted, which would invalidate a cached
     * EnumDef* into that array. */
    size_t anon_idx = (size_t)-1;
    for (size_t i = 0; i < pkg->enums.len; i++) {
        if (pkg->enums.data[i].tag && strcmp(pkg->enums.data[i].tag, "__pkg_anon") == 0) {
            anon_idx = i;
            break;
        }
    }
    for (size_t i = 0; i < tu->enums.len; i++) {
        EnumDef *ed = &tu->enums.data[i];
        int is_anon = !ed->tag || strncmp(ed->tag, "__anon_", 7) == 0;
        if (is_anon) {
            if (anon_idx == (size_t)-1) {
                enum_registry_add(&pkg->enums, "__pkg_anon", ed->loc);
                anon_idx = pkg->enums.len - 1;
            }
            EnumDef *anon_bucket = &pkg->enums.data[anon_idx];
            for (int c = 0; c < ed->num_constants; c++) {
                if (!pkg_find_enum_const(pkg, ed->constants[c].name))
                    enum_def_push_constant(anon_bucket, ed->constants[c].name, 1,
                                           ed->constants[c].value, ed->loc);
            }
            continue;
        }
        if (!enum_registry_find(&pkg->enums, ed->tag)) {
            EnumDef *ne = enum_registry_add(&pkg->enums, ed->tag, ed->loc);
            ne->has_underlying_type = ed->has_underlying_type;
            if (ed->has_underlying_type)
                ne->underlying_type = type_clone(ed->underlying_type);
            for (int c = 0; c < ed->num_constants; c++)
                enum_def_push_constant(ne, ed->constants[c].name, 1,
                                       ed->constants[c].value, ed->loc);
        }
    }
}

static void build_exports(Package *pkg) {
    typedef_registry_init(&pkg->typedefs);
    struct_registry_init(&pkg->structs);
    enum_registry_init(&pkg->enums);
    pkg->funcs = NULL;
    pkg->nfuncs = 0;
    pkg->globals = NULL;
    pkg->nglobals = 0;

    for (size_t f = 0; f < pkg->nfiles; f++)
        add_tu_exports(pkg, &pkg->files[f]);
}

/* ------------------------------------------------------------------ */
/* Load                                                                */
/* ------------------------------------------------------------------ */

/* Legacy `import IDENT;` entry point. */
Package *pkg_load(PkgContext *ctx, const char *name, SourceLoc loc) {
    return pkg_load_spec(ctx, name, NULL, NULL, loc);
}

/* The package whose source is being parsed right now: the top of the
 * loading stack, or the main module for its own top-level sources. */
static const char *importer_path_of(const PkgContext *ctx) {
    if (ctx->nloading > 0) return ctx->loading[ctx->nloading - 1];
    return ctx->module_path;
}

/* Go's internal rule: an import path with an `internal` element may only be
 * imported from inside the tree rooted at that element's parent
 * ("example.com/a/internal/x" is for example.com/a and below).  Returns 0
 * and sets *parent_out when the import is denied. */
static int internal_permits(const PkgContext *ctx, const char *spec,
                            char **parent_out) {
    *parent_out = NULL;
    const char *mark = NULL;
    for (const char *p = spec; *p; p++) {
        if (strncmp(p, "internal", 8) != 0) continue;
        int at_seg = (p == spec || p[-1] == '/');
        int end_seg = (p[8] == '\0' || p[8] == '/');
        if (at_seg && end_seg) { mark = p; break; }
    }
    if (!mark) return 1;
    size_t plen = (size_t)(mark - spec);
    if (plen > 0 && spec[plen - 1] == '/') plen--;
    if (plen == 0) return 1;      /* "internal/..." has no module prefix */
    char *parent = substr_n(spec, plen);
    const char *imp = importer_path_of(ctx);
    int ok = 0;
    if (imp) {
        size_t n = strlen(parent);
        ok = strncmp(imp, parent, n) == 0
          && (imp[n] == '\0' || imp[n] == '/');
    }
    *parent_out = parent;
    return ok;
}

Package *pkg_load_spec(PkgContext *ctx, const char *spec, const char *ref,
                       const char *qualifier, SourceLoc loc) {
    if (fakecc_had_error()) return NULL;
    if (!valid_import_path(spec) || !valid_ref(ref)) {
        die_at(loc.file, loc.line, loc.col,
               "invalid import path '%s'", spec ? spec : "(null)");
        return NULL;
    }
    int is_path = strchr(spec, '/') != NULL;
    if (is_path) {
        char *iparent = NULL;
        if (!internal_permits(ctx, spec, &iparent)) {
            const char *imp = importer_path_of(ctx);
            die_at(loc.file, loc.line, loc.col,
                   "use of internal package '%s' not allowed (imported from "
                   "'%s'; only code under '%s' may import it)",
                   spec, imp ? imp : "(main module)",
                   iparent ? iparent : spec);
            free(iparent);
            return NULL;
        }
        free(iparent);
    }
    const char *use_ref = ref;
    char *replaced = NULL;
    char *dir = NULL;
    int from_build_list = 0;

    /* After module resolution the build list is the only authority: one
     * version per module path, the maximum anyone required.  A missing
     * entry is a hard error instead of a silent extra download, because
     * that is what keeps every import on the same selected version. */
    if (ctx->mod_resolved && is_path) {
        const PkgModule *m = pkg_find_module(ctx, spec);
        if (!m) {
            die_at(loc.file, loc.line, loc.col,
                   "package '%s' is not provided by any module in the build "
                   "list; add it to fakecc.mod (fakecc mod tidy)", spec);
            return NULL;
        }
        const char *rest = spec + strlen(m->path);
        if (*rest == '/') rest++;
        dir = *rest ? path_join(m->dir, rest) : xstrdup(m->dir);
        use_ref = m->version;
        from_build_list = 1;
    }
    if (!from_build_list) {
        /* fakecc.mod: `require` pins a version, `replace` maps to a tree. */
        const ModRule *rule = find_rule(ctx, spec);
        if (rule) {
            if (!use_ref && rule->ref) use_ref = rule->ref;
            if (rule->replace) {
                const char *rest = spec + strlen(rule->path);
                if (*rest == '/') rest++;
                replaced = *rest ? path_join(rule->replace, rest)
                                 : xstrdup(rule->replace);
            }
        }
        /* `module X` makes X/sub resolve inside the main module. */
        if (!replaced && ctx->module_path && ctx->mod_dir) {
            size_t n = strlen(ctx->module_path);
            if (strncmp(spec, ctx->module_path, n) == 0
                && (spec[n] == '\0' || spec[n] == '/')) {
                const char *rest = spec[n] == '/' ? spec + n + 1 : "";
                replaced = *rest ? path_join(ctx->mod_dir, rest)
                                 : xstrdup(ctx->mod_dir);
            }
        }
    }

    /* Cycle check before cache: an in-progress package is already in the
     * cache shell, so a reverse import must die here. */
    if (loading_contains(ctx, spec)) {
        die_at(loc.file, loc.line, loc.col,
               "import cycle involving package '%s'", spec);
        free(replaced);
        return NULL;
    }

    Package *cached = is_path ? pkg_find_path_ver(ctx, spec, use_ref)
                              : pkg_find(ctx, spec);
    if (cached) {
        free(replaced);
        free(dir);
        register_alias(ctx, qualifier, cached);
        return cached;
    }

    if (!from_build_list) {
        if (replaced) {
            if (is_dir(replaced) && dir_has_c(replaced)) {
                dir = replaced;
            } else {
                die_at(loc.file, loc.line, loc.col,
                       "replacement directory '%s' for '%s' has no .c sources",
                       replaced, spec);
                free(replaced);
                return NULL;
            }
        } else if (is_path) {
            dir = find_pkg_dir_path(ctx, spec);
            if (!dir && is_remote_path(spec))
                dir = resolve_remote(ctx, spec, use_ref, loc);
        } else {
            dir = find_pkg_dir(ctx, spec);
        }
    }
    if (!dir) {
        die_at(loc.file, loc.line, loc.col,
               "package '%s' not found (search path has %d entries; "
               "module cache: %s)", spec, ctx->npaths,
               ctx->cache_dir ? ctx->cache_dir : "(default)");
        return NULL;
    }

    loading_push(ctx, spec);

    size_t nnames = 0;
    char **names = list_c_files(dir, &nnames);
    TokenArray *all_tokens = xmalloc(nnames * sizeof(TokenArray));
    for (size_t i = 0; i < nnames; i++) {
        char *fpath = path_join(dir, names[i]);
        char *src = read_file(fpath);
        token_array_init(&all_tokens[i]);
        lex(src, fpath, &all_tokens[i]);
        free(src);
        /* fpath stays alive: token locations point into it. */
    }

    /* Go: the package clause, not the directory basename, is the name. */
    char *decl_name = NULL;
    if (nnames > 0 && all_tokens[0].len >= 2
        && all_tokens[0].data[0].kind == TK_KW_PACKAGE
        && all_tokens[0].data[1].kind == TK_IDENT)
        decl_name = xstrdup(all_tokens[0].data[1].text);
    if (!decl_name) {
        const char *slash = strrchr(spec, '/');
        decl_name = xstrdup(slash ? slash + 1 : spec);
    }

    Package *pkg = xmalloc(sizeof(Package));
    memset(pkg, 0, sizeof(*pkg));
    pkg->name = decl_name;
    pkg->path = is_path ? xstrdup(spec) : NULL;
    pkg->ref = use_ref ? xstrdup(use_ref) : NULL;
    pkg->dir = dir;
    pkg->files = xmalloc(nnames * sizeof(TranslationUnit));
    memset(pkg->files, 0, nnames * sizeof(TranslationUnit));
    pkg->nfiles = nnames;
    pkg->owns_files = 1;
    for (size_t i = 0; i < nnames; i++) tu_init(&pkg->files[i]);

    /* Register early so same-package sibling lookups during parse see the
     * shell under its real package name. */
    pkgs_push(ctx, pkg);
    register_alias(ctx, qualifier, pkg);

    for (size_t i = 0; i < nnames; i++) {
        /* parse_in_pkg resolves imports recursively via this same ctx. */
        parse_in_pkg(&all_tokens[i], &pkg->files[i], ctx);
        if (fakecc_had_error()) break;
        if (!pkg->files[i].package.name
            || strcmp(pkg->files[i].package.name, decl_name) != 0) {
            die_at(pkg->files[i].package.loc.file,
                   pkg->files[i].package.loc.line,
                   pkg->files[i].package.loc.col,
                   "package name '%s' does not match package '%s'",
                   pkg->files[i].package.name
                       ? pkg->files[i].package.name : "(none)",
                   decl_name);
            break;
        }
        /* Legacy `import IDENT;` still requires directory == package name. */
        if (!is_path && strcmp(decl_name, spec) != 0) {
            die_at(pkg->files[i].package.loc.file,
                   pkg->files[i].package.loc.line,
                   pkg->files[i].package.loc.col,
                   "package name '%s' does not match directory '%s'",
                   decl_name, spec);
            break;
        }
        token_array_free(&all_tokens[i]);
        free(names[i]);
    }
    free(all_tokens);
    free(names);

    build_exports(pkg);
    loading_pop(ctx);
    return pkg;
}

Package *pkg_register_tus(PkgContext *ctx, const char *name,
                          TranslationUnit **tus, size_t ntus) {
    if (!name || !ntus) return NULL;
    Package *exist = pkg_find(ctx, name);
    if (exist) {
        /* Merge exports (first name wins).  Do not append to exist->files:
         * directory packages own those TUs; CLI TUs stay with the driver. */
        for (size_t i = 0; i < ntus; i++)
            add_tu_exports(exist, tus[i]);
        return exist;
    }
    Package *pkg = xmalloc(sizeof(Package));
    memset(pkg, 0, sizeof(*pkg));
    pkg->name = xstrdup(name);
    pkg->dir = NULL;
    pkg->owns_files = 0;
    /* Shallow-copy TU structs so build_exports can index them contiguously.
     * Heap ownership of AST nodes stays with the caller's TUs. */
    pkg->files = xmalloc(ntus * sizeof(TranslationUnit));
    pkg->nfiles = ntus;
    for (size_t i = 0; i < ntus; i++)
        pkg->files[i] = *tus[i];
    pkgs_push(ctx, pkg);
    build_exports(pkg);
    /* Exports are deep-cloned into pkg->funcs/globals/typedefs/...; the shallow
     * copies are no longer needed.  Drop them now so they never dangle once the
     * driver frees its TUs in Phase 2 (owns_files is already 0, so pkg_ctx_free
     * will not free them).  After this the package is identified as a user
     * package solely by owns_files == 0. */
    free(pkg->files);
    pkg->files = NULL;
    pkg->nfiles = 0;
    return pkg;
}

/* ------------------------------------------------------------------ */
/* `fakecc mod` subcommands                                            */
/* ------------------------------------------------------------------ */

static int mod_cmd_list(const PkgContext *ctx) {
    for (size_t i = 0; i < ctx->nmodules; i++) {
        const PkgModule *m = &ctx->modules[i];
        if (m->is_main) printf("%s (main)\n", m->path);
        else if (m->version) printf("%s %s\n", m->path, m->version);
        else printf("%s\n", m->path);
    }
    return 0;
}

/* Every edge in the module graph, "parent child@version". */
static int mod_cmd_graph(PkgContext *ctx) {
    int rc = 0;
    for (size_t i = 0; i < ctx->nmodules; i++) {
        const PkgModule *m = &ctx->modules[i];
        ReqVec q;
        memset(&q, 0, sizeof(q));
        if (read_dependency_mod(ctx, m->dir, m->path, &q)) rc = 1;
        for (size_t k = 0; k < q.n; k++)
            printf("%s %s@%s\n", m->path, q.items[k].mpath,
                   q.items[k].version ? q.items[k].version : "HEAD");
        reqvec_free(&q);
    }
    return rc;
}

static int mod_cmd_verify(PkgContext *ctx) {
    SumTable sums;
    memset(&sums, 0, sizeof(sums));
    if (!ctx->sum_path) {
        fprintf(stderr, "fakecc mod verify: no module file\n");
        return 1;
    }
    sum_table_load(ctx->sum_path, &sums);
    int bad = 0;
    for (size_t i = 0; i < ctx->nmodules; i++) {
        const PkgModule *m = &ctx->modules[i];
        if (!m->sum) continue;                     /* local tree: not checked */
        char *h = module_content_hash(m->dir);
        const char *k = sum_table_find(&sums, m->path,
                                       m->version ? m->version : "HEAD");
        if (!k) {
            printf("%s %s: missing from fakecc.sum\n", m->path,
                   m->version ? m->version : "HEAD");
            bad = 1;
        } else if (strcmp(k, h) != 0) {
            printf("%s %s: checksum mismatch\n", m->path,
                   m->version ? m->version : "HEAD");
            bad = 1;
        }
        free(h);
    }
    sum_table_free(&sums);
    if (!bad) printf("all modules verified\n");
    return bad;
}

/* Module paths imported directly by the main module's own sources. */
static void collect_direct(PkgContext *ctx, StrVec *out) {
    ReqVec q;
    memset(&q, 0, sizeof(q));
    if (ctx->mod_dir) scan_dir_imports(ctx, ctx->mod_dir, &q, 0, 24);
    for (size_t i = 0; i < q.n; i++) {
        int dup = 0;
        for (size_t k = 0; k < out->n; k++)
            if (strcmp(out->items[k], q.items[i].mpath) == 0) { dup = 1; break; }
        if (!dup) strvec_push(out, q.items[i].mpath);
    }
    reqvec_free(&q);
}

/* Modules the build actually needs: the ones the main module imports, plus
 * everything their own sources import, transitively.  Anything else is a
 * stale require that tidy drops. */
static void collect_used(PkgContext *ctx, StrVec *used) {
    size_t head = 0;
    while (head < used->n) {
        const char *mpath = used->items[head++];
        const PkgModule *m = pkg_find_module(ctx, mpath);
        if (!m || !m->dir) continue;
        ReqVec q;
        memset(&q, 0, sizeof(q));
        scan_dir_imports(ctx, m->dir, &q, 0, 2);
        /* A used module also keeps its own requirements: that is what makes
         * the "// indirect" lines of a pruned module file complete. */
        read_dependency_mod(ctx, m->dir, m->path, &q);
        for (size_t i = 0; i < q.n; i++) {
            int dup = 0;
            for (size_t k = 0; k < used->n; k++)
                if (strcmp(used->items[k], q.items[i].mpath) == 0) { dup = 1; break; }
            if (!dup) strvec_push(used, q.items[i].mpath);
        }
        reqvec_free(&q);
    }
}

static int mod_cmd_tidy(PkgContext *ctx) {
    if (!ctx->mod_dir || !ctx->module_path) {
        fprintf(stderr, "fakecc mod tidy: no module file to rewrite\n");
        return 1;
    }
    if (ctx->mod_readonly) {
        fprintf(stderr,
                "fakecc mod tidy: -mod=readonly forbids updating fakecc.mod\n");
        return 1;
    }
    StrVec direct;
    memset(&direct, 0, sizeof(direct));
    collect_direct(ctx, &direct);
    StrVec used;
    memset(&used, 0, sizeof(used));
    for (size_t i = 0; i < direct.n; i++) strvec_push(&used, direct.items[i]);
    collect_used(ctx, &used);

    size_t cap = 4096;
    for (size_t i = 0; i < ctx->nmodules; i++)
        cap += strlen(ctx->modules[i].path) + 64;
    for (size_t i = 0; i < ctx->nrules; i++)
        cap += strlen(ctx->rules[i].path) + 64;
    char *buf = xmalloc(cap);
    size_t off = 0;
    int n = snprintf(buf, cap, "module %s\n\nrequire (\n", ctx->module_path);
    if (n > 0) off = (size_t)n;
    int written = 0;
    for (size_t i = 0; i < ctx->nmodules; i++) {
        const PkgModule *m = &ctx->modules[i];
        if (m->is_main || !m->version) continue;
        /* Only modules some package actually imports survive. */
        int needed = 0;
        for (size_t k = 0; k < used.n; k++)
            if (strcmp(used.items[k], m->path) == 0) { needed = 1; break; }
        if (!needed) continue;
        int is_direct = 0;
        for (size_t k = 0; k < direct.n; k++)
            if (strcmp(direct.items[k], m->path) == 0) { is_direct = 1; break; }
        n = snprintf(buf + off, cap - off, "\t%s %s%s\n", m->path, m->version,
                     is_direct ? "" : " // indirect");
        if (n > 0) off += (size_t)n;
        written++;
    }
    n = snprintf(buf + off, cap - off, ")\n");
    if (n > 0) off += (size_t)n;
    for (size_t i = 0; i < ctx->nrules; i++) {
        const ModRule *r = &ctx->rules[i];
        n = 0;
        if (r->is_exclude && r->ref)
            n = snprintf(buf + off, cap - off, "\nexclude %s %s\n", r->path, r->ref);
        else if (r->is_retract && r->ref)
            n = snprintf(buf + off, cap - off, "\nretract %s\n", r->ref);
        else if (r->replace)
            n = snprintf(buf + off, cap - off, "\nreplace %s => %s\n",
                         r->path, r->replace);
        if (n > 0) off += (size_t)n;
    }
#ifndef FAKECC_SELFHOST
    char *path = path_join(ctx->mod_dir, "fakecc.mod");
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "fakecc mod tidy: cannot write '%s'\n", path);
        free(path);
        free(buf);
        strvec_free(&direct);
        return 1;
    }
    fwrite(buf, 1, off, f);
    fclose(f);
    free(path);
    printf("rewrote fakecc.mod (%d modules)\n", written);
#else
    printf("fakecc mod tidy: the self-hosted compiler cannot rewrite fakecc.mod\n");
#endif
    free(buf);
    strvec_free(&direct);
    strvec_free(&used);
    return 0;
}

/* ---- fakecc get ---------------------------------------------------- */

/* Newest released version of `mpath` according to the repository's tags.
 * A module in a subdirectory is released under "<subdir>/vX.Y.Z". */
static char *find_latest_version(PkgContext *ctx, const char *mpath) {
    char *repo = module_repo_root(mpath);
    char *sub = module_subdir(mpath);
#ifdef FAKECC_SELFHOST
    free(repo);
    free(sub);
    return NULL;
#else
    if (ctx->offline || !ctx->allow_remote) {
        free(repo);
        free(sub);
        return NULL;
    }
    char *url = xmalloc(strlen(repo) + 16);
    snprintf(url, strlen(repo) + 16, "https://%s", repo);
    char *root = cache_root(ctx);
    char *probe = path_join(root, "probe");
    ensure_dirs(probe);          /* ensure_dirs creates parents only */
    free(probe);
    size_t sn = strlen(root) + 32;
    char *scratch = xmalloc(sn);
    snprintf(scratch, sn, "%s/.ls-remote", root);
    size_t an = strlen(url) + 64;
    char *args = xmalloc(an);
    snprintf(args, an, "ls-remote --tags --refs \"%s\"", url);
    char *out = git_capture(".", args, scratch);
    free(args);
    free(scratch);
    free(url);
    free(root);
    char *best = NULL;
    PkgVersion best_v;
    memset(&best_v, 0, sizeof(best_v));
    int have = 0;
    if (out) {
        char *q = out;
        while (*q) {
            char *line = q;
            char *nl = strchr(q, '\n');
            if (nl) { *nl = '\0'; q = nl + 1; } else q += strlen(q);
            char *tag = strstr(line, "refs/tags/");
            if (!tag) continue;
            tag += strlen("refs/tags/");
            const char *ver = tag;
            if (sub[0]) {
                size_t n = strlen(sub);
                if (strncmp(tag, sub, n) != 0 || tag[n] != '/') continue;
                ver = tag + n + 1;
            } else if (strchr(tag, '/')) {
                continue;      /* a nested module's tag */
            }
            char *canon = pkg_version_normalize(ver);
            if (!canon) continue;
            PkgVersion v;
            if (pkg_version_parse(canon, &v) == 0) {
                if (!have || pkg_version_cmp(&v, &best_v) > 0) {
                    if (have) pkg_version_free(&best_v);
                    best_v = v;
                    have = 1;
                    free(best);
                    best = canon;
                    continue;
                }
                pkg_version_free(&v);
            }
            free(canon);
        }
        free(out);
    }
    if (have) pkg_version_free(&best_v);
    free(repo);
    free(sub);
    return best;
#endif
}

/* Newest release of `mpath`, or a hard error when there is none. */
static char *latest_version_of(PkgContext *ctx, const char *mpath,
                               SourceLoc loc) {
    char *best = find_latest_version(ctx, mpath);
    if (!best)
        die_at(loc.file, loc.line, loc.col,
               "no released version found for module '%s' (or network access "
               "is disabled)", mpath);
    return best;
}

#ifdef FAKECC_SELFHOST
/* The self-hosted compiler has no writable module file support. */
int pkg_get_command(PkgContext *ctx, int argc, char **argv) {
    (void)ctx;
    (void)argc;
    (void)argv;
    fprintf(stderr, "fakecc get: the self-hosted compiler cannot rewrite "
                    "fakecc.mod\n");
    return 1;
}
#else
/* Rewrite the version of one require line in fakecc.mod, adding the line
 * when the module is not required yet.  Returns 0 on success. */
static int modfile_set_require(const char *modfile, const char *path,
                               const char *version) {
    size_t n = 0;
    char *buf = read_file_soft(modfile, &n);
    if (!buf) return -1;
    size_t cap = n + strlen(path) + strlen(version) + 128;
    char *out = xmalloc(cap);
    size_t off = 0;
    int replaced = 0;
    int in_block = 0;
    char *p = buf;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = '\0'; p = nl + 1; } else p += strlen(p);
        const char *s = line;
        while (*s == ' ' || *s == '\t' || *s == '\r') s++;
        size_t indent = (size_t)(s - line);
        if (strncmp(s, "require", 7) == 0) {
            const char *r = s + 7;
            while (*r == ' ' || *r == '\t') r++;
            if (strcmp(r, "(") == 0) {
                in_block = 1;
                off += (size_t)snprintf(out + off, cap - off, "%s\n", line);
                continue;
            }
        }
        if (in_block && strcmp(s, ")") == 0 && !replaced) {
            off += (size_t)snprintf(out + off, cap - off, "\t%s %s\n",
                                    path, version);
            replaced = 1;
        }
        size_t pn = strlen(path);
        if (strncmp(s, path, pn) == 0 && (s[pn] == ' ' || s[pn] == '\t')) {
            const char *comment = strstr(s, "//");
            off += (size_t)snprintf(out + off, cap - off, "%.*s %s%s%s\n",
                                    (int)(indent + pn), line, version,
                                    comment ? " " : "",
                                    comment ? comment : "");
            replaced = 1;
            continue;
        }
        if (strcmp(s, ")") == 0) in_block = 0;
        off += (size_t)snprintf(out + off, cap - off, "%s\n", line);
    }
    if (!replaced) {
        off += (size_t)snprintf(out + off, cap - off, "\nrequire %s %s\n",
                                path, version);
    }
    FILE *f = fopen(modfile, "wb");
    if (!f) { free(buf); free(out); return -1; }
    fwrite(out, 1, off, f);
    fclose(f);
    free(buf);
    free(out);
    return 0;
}

int pkg_get_command(PkgContext *ctx, int argc, char **argv) {
    if (!ctx->mod_dir) {
        fprintf(stderr, "fakecc get: no fakecc.mod found\n");
        return 1;
    }
    if (ctx->mod_readonly) {
        fprintf(stderr, "fakecc get: -mod=readonly forbids updating fakecc.mod\n");
        return 1;
    }
    char *modfile = path_join(ctx->mod_dir, "fakecc.mod");
    size_t orig_n = 0;
    char *orig = read_file_soft(modfile, &orig_n);
    const char *targets[16];
    int ntargets = 0;
    int upgrade_all = 0;
    for (int i = 0; i < argc && ntargets < 16; i++) {
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "--upgrade") == 0) {
            upgrade_all = 1;
            continue;
        }
        if (argv[i][0] == '-' && argv[i][1] == '-') continue;
        targets[ntargets++] = argv[i];
    }
    if (ntargets == 0 && !upgrade_all) {
        fprintf(stderr, "usage: fakecc get <module>[@<version>|@latest] [-u]\n");
        free(modfile);
        return 2;
    }
    int rc = 0;
    SourceLoc none = {0};
    /* -u with no targets upgrades every requirement. */
    char *all_paths[64];
    int nall = 0;
    if (upgrade_all && ntargets == 0) {
        for (size_t i = 0; i < ctx->nrules && nall < 64; i++) {
            ModRule *r = &ctx->rules[i];
            if (r->is_exclude || r->is_retract || r->replace || !r->path) continue;
            all_paths[nall++] = xstrdup(r->path);
        }
        for (int i = 0; i < nall; i++) targets[i] = all_paths[i];
        ntargets = nall;
    }
    for (int i = 0; i < ntargets; i++) {
        const char *spec = targets[i];
        char *path = NULL, *want = NULL;
        const char *at = strrchr(spec, '@');
        if (at && at != spec) {
            path = substr_n(spec, (size_t)(at - spec));
            want = xstrdup(at + 1);
        } else {
            path = xstrdup(spec);
        }
        char *version = NULL;
        if (!want || strcmp(want, "latest") == 0) {
            version = latest_version_of(ctx, path, none);
        } else {
            version = pkg_version_normalize(want);
            if (!version) {
                die_at(NULL, 0, 0,
                       "fakecc get: '%s' is not a semantic version", want);
                rc = 1;
            }
        }
        if (version && !check_module_requirement(path, version, none)) rc = 1;
        if (version && rc == 0) {
            if (modfile_set_require(modfile, path, version) != 0) {
                fprintf(stderr, "fakecc get: cannot write '%s'\n", modfile);
                rc = 1;
            } else {
                printf("%s %s\n", path, version);
            }
        }
        free(version);
        free(path);
        free(want);
    }
    for (int i = 0; i < nall; i++) free(all_paths[i]);

    /* Download what the edited module file now asks for and record it. */
    if (rc == 0 && !fakecc_had_error()) {
        PkgContext fresh;
        pkg_ctx_init(&fresh);
        if (ctx->cache_dir) pkg_ctx_set_cache_dir(&fresh, ctx->cache_dir);
        if (ctx->offline) pkg_ctx_set_offline(&fresh, 1);
        fresh.allow_remote = ctx->allow_remote;
        if (pkg_ctx_load_modfile(&fresh, modfile) != 0) {
            fprintf(stderr, "fakecc get: cannot re-read '%s'\n", modfile);
            rc = 1;
        } else {
            fresh.sum_path = ctx->sum_path ? xstrdup(ctx->sum_path) : NULL;
            fresh.mod_scan_dir = 1;
            if (pkg_ctx_resolve_modules(&fresh, NULL, 0) != FAKECC_OK) rc = 1;
        }
        pkg_ctx_free(&fresh);
    }
    if (fakecc_had_error()) rc = 1;
    /* A failed get must not leave a half-applied requirement behind. */
    if (rc != 0 && orig) {
        FILE *f = fopen(modfile, "wb");
        if (f) {
            fwrite(orig, 1, orig_n, f);
            fclose(f);
        }
    }
    free(orig);
    free(modfile);
    return rc;
}

#endif

int pkg_mod_command(PkgContext *ctx, int argc, char **argv) {
    if (argc < 1 || !argv || !argv[0]) {
        fprintf(stderr,
                "usage: fakecc mod <tidy|graph|list|verify|download>\n");
        return 2;
    }
    const char *cmd = argv[0];
    if (strcmp(cmd, "tidy") == 0) return mod_cmd_tidy(ctx);
    if (strcmp(cmd, "graph") == 0) return mod_cmd_graph(ctx);
    if (strcmp(cmd, "list") == 0) return mod_cmd_list(ctx);
    if (strcmp(cmd, "verify") == 0) return mod_cmd_verify(ctx);
    if (strcmp(cmd, "download") == 0) {
        printf("downloaded %d modules\n", (int)ctx->nmodules);
        return 0;
    }
    fprintf(stderr, "fakecc mod: unknown subcommand '%s'\n", cmd);
    return 2;
}
