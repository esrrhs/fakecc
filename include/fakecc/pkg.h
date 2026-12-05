#ifndef FAKECC_PKG_H
#define FAKECC_PKG_H

#include "fakecc/ast.h"
#include <stddef.h>
#include "fakecc/common.h"

/* Package loader: directory-per-package, Go-style `import name;`.
 * Qualification (runtime.printf) is a front-end concept only — ELF symbols stay
 * unmangled, so an imported name resolves to the same linker symbol as an
 * `extern` declaration of the same identifier. */

typedef struct Package Package;
typedef struct PkgContext PkgContext;

/* One exported top-level function (non-static). */
typedef struct {
    char *name;
    Type ret_type;          /* cloned */
    Type *param_types;       /* cloned; dynamically allocated */
    int param_cap;         /* capacity of param_types array */
    int arity;
    int is_variadic;
    int is_extern;          /* declaration-only */
    SourceLoc loc;
    TranslationUnit *tu;    /* defining file (not owned) */
} PkgFuncExport;

/* One exported top-level global (non-static). */
typedef struct {
    char *name;
    Type type;              /* cloned */
    int is_extern;
    SourceLoc loc;
    TranslationUnit *tu;
} PkgGlobalExport;

struct Package {
    char *name;                 /* package clause name (`package X;`) */
    char *path;                 /* import path it was loaded by, else NULL */
    char *ref;                  /* @ref used for this package, else NULL */
    char *dir;                  /* absolute-ish path used to load it */
    TranslationUnit *files;     /* array of TUs, one per .c */
    size_t nfiles;
    int owns_files;             /* 1 = pkg_ctx_free calls tu_free on each file */
    PkgFuncExport *funcs;
    size_t nfuncs;
    PkgGlobalExport *globals;
    size_t nglobals;
    /* Aggregated type registries: clones of non-private typedefs/structs/enums
     * from every file. Used for qualified type names (runtime.FILE), qualified
     * enum constants (`pkg.TE_FUNCTION0`, including anonymous enums), and
     * same-package unqualified fallback. */
    TypedefRegistry typedefs;
    StructRegistry structs;
    EnumRegistry enums;
};

/* An import qualifier that differs from the package's real name.  Go allows
 * `import foo "example.com/bar";`; `foo.sym` must still resolve, so the
 * context keeps a qualifier -> Package map alongside the package cache. */
typedef struct {
    char *qual;
    Package *pkg;               /* not owned */
} PkgAlias;

/* One `require` / `replace` line from fakecc.mod. */
typedef struct {
    char *path;                 /* module path */
    char *ref;                  /* required version (may be NULL) */
    char *replace;              /* local directory (may be NULL) */
} ModRule;

struct PkgContext {
    char **search_paths;        /* owned; searched in order */
    int npaths;
    Package **pkgs;             /* owned pointers; cache of loaded packages */
    size_t npkgs;
    size_t cap_pkgs;
    /* Stack of import specs currently being loaded (cycle detection). */
    char **loading;
    size_t nloading;
    size_t cap_loading;
    PkgAlias *aliases;          /* qualifier -> Package */
    size_t naliases;
    size_t cap_aliases;
    /* Go-style module cache and module file. */
    char *cache_dir;            /* owned; root of the download cache */
    char *mod_dir;              /* owned; directory holding fakecc.mod */
    char *module_path;          /* owned; `module` line */
    ModRule *rules;             /* owned */
    size_t nrules;
    size_t cap_rules;
    int offline;                /* 1 = never fetch from the network */
    int allow_remote;           /* 0 in the self-hosted (no-libc) compiler */
};

void pkg_ctx_init(PkgContext *ctx);
void pkg_ctx_free(PkgContext *ctx);
/* Append a directory to the search path (deduped). */
void pkg_ctx_add_path(PkgContext *ctx, const char *dir);
/* Root of the Go-style module cache.  NULL picks pkg_default_cache_dir(). */
void pkg_ctx_set_cache_dir(PkgContext *ctx, const char *dir);
char *pkg_default_cache_dir(void);
/* 1 forbids network fetches; only local paths and cached repos are used. */
void pkg_ctx_set_offline(PkgContext *ctx, int offline);
/* Read a fakecc.mod (module / require / replace). Returns 0 on success. */
int pkg_ctx_load_modfile(PkgContext *ctx, const char *path);

/* Legacy `import IDENT;` entry point.  Kept for the driver and the tests. */
Package *pkg_load(PkgContext *ctx, const char *name, SourceLoc loc);

/* Go-style import.  `spec` is an import path ("github.com/u/r/sub") or a
 * legacy simple name; `ref` is an optional tag/branch/commit; `qualifier` is
 * an optional explicit alias.  Resolves local directories first, then the
 * module cache, then downloads from the network.  Dies with a diagnostic on
 * missing packages, bad paths, or import cycles. */
Package *pkg_load_spec(PkgContext *ctx, const char *spec, const char *ref,
                       const char *qualifier, SourceLoc loc);

/* Register already-parsed TUs as package `name` for same-package visibility.
 * Does not take ownership of the TUs (caller frees them).  If `name` is
 * already loaded (e.g. builtin rt), the TUs' exports are merged into that
 * package (first name wins) instead of being dropped.
 * Safe to call after each CLI file is parsed so later siblings see typedefs. */
Package *pkg_register_tus(PkgContext *ctx, const char *name,
                          TranslationUnit **tus, size_t ntus);

/* Look up a previously loaded package; NULL if never loaded.  `pkg_find`
 * also resolves import aliases registered by `import alias "path";`. */
Package *pkg_find(const PkgContext *ctx, const char *name);
/* Look up by import path (the cache key for path imports). */
Package *pkg_find_path(const PkgContext *ctx, const char *path);

/* Export-table lookups (NULL / 0 if absent). */
const PkgFuncExport *pkg_find_func(const Package *pkg, const char *name);
const PkgGlobalExport *pkg_find_global(const Package *pkg, const char *name);
const Type *pkg_find_typedef(const Package *pkg, const char *name);
const StructDef *pkg_find_struct(const Package *pkg, const char *name);
const EnumDef *pkg_find_enum(const Package *pkg, const char *name);
const EnumConstant *pkg_find_enum_const(const Package *pkg, const char *name);

/* Clone a StructDef (and its members) into `dst` under the same tag.
 * Dies if `dst` already has a differently-shaped struct with that tag. */
void pkg_clone_struct_into(StructRegistry *dst, const StructDef *src);

/* Clone a typedef (and any referenced struct) into `tu`. Idempotent if the
 * local typedef already matches; dies on conflicting redefinition. */
void pkg_import_typedef(TranslationUnit *tu, const char *name, const Type *src,
                        const Package *pkg);

/* Suggest which package exports `name` (for "did you mean?" diagnostics).
 * Searches loaded packages only. Returns package name or NULL. */
const char *pkg_suggest_export(const PkgContext *ctx, const char *name);
/* Every .c in a package directory, sorted by name (see pkg.c).  Caller frees
 * the array and each element.  *n_out is set even on failure. */
char **pkg_list_sources(const char *dir, size_t *n_out);

#endif /* FAKECC_PKG_H */
