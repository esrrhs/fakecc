#define _GNU_SOURCE
#include "fakecc/pkg.h"
#include "fakecc/lexer.h"
#include "fakecc/parser.h"
#include "fakecc/common.h"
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

Package *pkg_find_path(const PkgContext *ctx, const char *path) {
    if (!path) return NULL;
    for (size_t i = 0; i < ctx->npkgs; i++)
        if (ctx->pkgs[i]->path && strcmp(ctx->pkgs[i]->path, path) == 0)
            return ctx->pkgs[i];
    return NULL;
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
    sd->is_packed = src->is_packed;
    sd->is_big_endian = src->is_big_endian;
    for (int i = 0; i < src->num_members; i++) {
        struct_def_push_member(sd, src->members[i].name,
                               src->members[i].type,
                               src->members[i].bit_width);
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
            pkg_clone_struct_into(&tu->structs, sd);
        /* Refresh width from the (possibly just-cloned) local registry. */
        StructDef *local = struct_registry_find(&tu->structs, t.tag);
        if (local) t.width = local->size;
    } else if (t.kind == TY_PTR && t.pointee && t.pointee->kind == TY_STRUCT
               && t.pointee->tag) {
        const StructDef *sd = pkg_find_struct(pkg, t.pointee->tag);
        if (sd)
            pkg_clone_struct_into(&tu->structs, sd);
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

static int ends_with_c(const char *name) {
    size_t n = strlen(name);
    return n >= 2 && name[n - 2] == '.' && name[n - 1] == 'c';
}

/* Every .c in a package directory, sorted by name.  The compile cache needs a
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
        if (!ends_with_c(e)) continue;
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

/* Defined below; declared here because the self-host directory probe runs
 * before it in this file. */
static int c_file_matches_target(const char *name);

/* True if dir contains at least one *.c file for the current target. */
static int dir_has_c(const char *dir) {
    void *d = pkg_dir_open(dir);
    if (!d) return 0;
    int found = 0;
    const char *name;
    while ((name = pkg_dir_next(d)) != NULL) {
        if (ends_with_c(name) && c_file_matches_target(name)) { found = 1; break; }
    }
    pkg_dir_close(d);
    return found;
}

/* Find <search>/name/ that contains at least one .c file. Caller frees. */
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

static void mod_add_rule(PkgContext *ctx, const char *path,
                         const char *ref, const char *replace) {
    ModRule *r = NULL;
    for (size_t i = 0; i < ctx->nrules; i++)
        if (strcmp(ctx->rules[i].path, path) == 0) { r = &ctx->rules[i]; break; }
    if (!r) {
        if (ctx->nrules >= ctx->cap_rules) {
            ctx->cap_rules = ctx->cap_rules ? ctx->cap_rules * 2 : 4;
            ctx->rules = xrealloc(ctx->rules,
                                  ctx->cap_rules * sizeof(ModRule));
        }
        r = &ctx->rules[ctx->nrules++];
        memset(r, 0, sizeof(*r));
        r->path = xstrdup(path);
    }
    if (ref) { free(r->ref); r->ref = xstrdup(ref); }
    if (replace) { free(r->replace); r->replace = xstrdup(replace); }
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
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = '\0'; p = nl + 1; }
        else p += strlen(p);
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
        if (strcmp(words[0], "module") == 0 && nw >= 2) {
            free(ctx->module_path);
            ctx->module_path = xstrdup(words[1]);
        } else if (strcmp(words[0], "require") == 0 && nw >= 2) {
            mod_add_rule(ctx, words[1], nw >= 3 ? words[2] : NULL, NULL);
        } else if (strcmp(words[0], "replace") == 0 && nw >= 4
                   && strcmp(words[2], "=>") == 0) {
            const char *d = words[3];
            int absolute = d[0] == '/' || d[0] == '\\'
                        || (d[1] == ':' && d[0] >= 'A' && d[0] <= 'z');
            char *resolved;
            if (absolute) resolved = xstrdup(d);
            else resolved = path_join(ctx->mod_dir, d);
            mod_add_rule(ctx, words[1], NULL, resolved);
            free(resolved);
        }
    }
    free(buf);
    return 0;
}

/* Longest matching rule; a repository rule covers all its subpackages. */
static const ModRule *find_rule(const PkgContext *ctx, const char *path) {
    const ModRule *best = NULL;
    size_t bestlen = 0;
    for (size_t i = 0; i < ctx->nrules; i++) {
        const char *r = ctx->rules[i].path;
        size_t n = strlen(r);
        if (n >= bestlen && strncmp(path, r, n) == 0
            && (path[n] == '\0' || path[n] == '/')) {
            best = &ctx->rules[i];
            bestlen = n;
        }
    }
    return best;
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
        snprintf(cmd, cmd_n,
                 "git -C \"%s\" fetch --quiet --depth 1 origin \"%s\" "
                 "&& git -C \"%s\" checkout --quiet FETCH_HEAD",
                 dst, ref, dst);
        if (system(cmd) != 0)
            fprintf(stderr,
                    "fakecc: warning: cannot check out ref '%s' in '%s'; "
                    "using the default branch\n", ref, dst);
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

/* Collect *.c basenames in dir, sorted. Caller frees names and the array. */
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
    if (n < 2 || strcmp(name + n - 2, ".c") != 0) return 0;

    const TargetDesc *t = target_current();
    /* Strip the .c and split the remaining underscores.  The last two
     * components may be an OS and/or an arch tag; anything else is part of
     * the unit's own name and never matches a tag. */
    static const char *const os_tags[] = { "linux", "darwin", "windows" };
    static const char *const arch_tags[] = { "amd64", "arm64" };

    size_t end = n - 2;                /* exclusive end of the stem */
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
        if (ends_with_c(name) && c_file_matches_target(name)) {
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

Package *pkg_load_spec(PkgContext *ctx, const char *spec, const char *ref,
                       const char *qualifier, SourceLoc loc) {
    if (fakecc_had_error()) return NULL;
    if (!valid_import_path(spec) || !valid_ref(ref)) {
        die_at(loc.file, loc.line, loc.col,
               "invalid import path '%s'", spec ? spec : "(null)");
        return NULL;
    }
    int is_path = strchr(spec, '/') != NULL;
    const char *use_ref = ref;
    char *replaced = NULL;

    /* fakecc.mod: `require` pins a version, `replace` maps to a local tree. */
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
    /* `module example.com/me/app` makes app/sub resolve inside the module. */
    if (!replaced && ctx->module_path && ctx->mod_dir) {
        size_t n = strlen(ctx->module_path);
        if (strncmp(spec, ctx->module_path, n) == 0
            && (spec[n] == '\0' || spec[n] == '/')) {
            const char *rest = spec[n] == '/' ? spec + n + 1 : "";
            replaced = *rest ? path_join(ctx->mod_dir, rest)
                             : xstrdup(ctx->mod_dir);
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

    Package *cached = is_path ? pkg_find_path(ctx, spec) : pkg_find(ctx, spec);
    if (cached) {
        free(replaced);
        register_alias(ctx, qualifier, cached);
        return cached;
    }

    char *dir = NULL;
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
