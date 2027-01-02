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

/* One `require` / `replace` / `exclude` / `retract` line from fakecc.mod. */
typedef struct {
    char *path;                 /* module path */
    char *ref;                  /* required version (may be NULL) */
    char *replace;              /* local directory (may be NULL) */
    int is_exclude;             /* 1 = exclude this version of path */
    int is_retract;             /* 1 = path is ignored by "latest" queries */
    int is_indirect;            /* require came from a dependency */
} ModRule;

/* ---- Go-style semantic versions ---------------------------------- */

/* A parsed semantic version: vMAJOR.MINOR.PATCH[-pre][+meta].  Build
 * metadata is dropped after parsing (Go ignores it when ordering) and
 * "+incompatible" is kept because it sorts after the plain release. */
typedef struct {
    unsigned long long major;
    unsigned long long minor;
    unsigned long long patch;
    char *pre;                  /* owned; pre-release string, NULL if none */
    int incompatible;           /* had a +incompatible suffix */
    int valid;                  /* 1 when parsing succeeded */
} PkgVersion;

void pkg_version_free(PkgVersion *v);
/* Parse "v1.2.3[-pre][+meta]".  Returns 0 on success, -1 when invalid. */
int pkg_version_parse(const char *s, PkgVersion *out);
/* strcmp-style ordering: <0, 0, >0.  Invalid versions compare equal. */
int pkg_version_cmp(const PkgVersion *a, const PkgVersion *b);
/* Canonical spelling ("v1.2.0", "v1.2.0-rc1", "v2.0.0+incompatible"). */
char *pkg_version_string(const PkgVersion *v);
/* Normalise a ref to a canonical version: "v1" -> "v1.0.0".  Returns NULL
 * for refs that are not semantic versions (branch names, "HEAD", raw
 * commit hashes), which are not allowed in a module file. */
char *pkg_version_normalize(const char *ref);
/* 1 when `ref` is already a canonical semantic version. */
int pkg_version_is_canonical(const char *ref);

/* ---- module graph and the MVS build list -------------------------- */

/* One entry of the final build list: exactly one version per module path. */
typedef struct {
    char *path;                 /* module path, major suffix included */
    char *version;              /* canonical selected version, NULL if none */
    char *dir;                  /* directory holding the module's packages */
    char *sum;                  /* content hash, hex; NULL when unknown */
    int is_main;                /* the main module (no download) */
    int indirect;               /* only reachable through another module */
} PkgModule;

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
    /* Module graph and the build list minimal version selection produced.
     * `pkg_ctx_resolve_modules` fills these before parsing starts; an empty
     * build list means the caller is using the legacy local-only path. */
    PkgModule *modules;         /* owned */
    size_t nmodules;
    size_t cap_modules;
    char **seen_reqs;           /* owned "path@version" keys already expanded */
    size_t nseen;
    size_t cap_seen;
    char *sum_path;             /* owned; fakecc.sum next to fakecc.mod */
    int mod_readonly;           /* --mod=readonly: never write mod/sum files */
    int mod_scan_dir;           /* 1 = scan the whole module dir for imports
                                 * (mod subcommands; go build does not) */
    int mod_resolved;           /* 1 once the build list is final */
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
/* Read a fakecc.mod (module / require / replace / exclude / retract).
 * Returns 0 on success. */
int pkg_ctx_load_modfile(PkgContext *ctx, const char *path);

/* Resolve the module graph and compute the minimal-version-selection build
 * list.  `files` are the command-line sources being compiled: each is
 * scanned for imports, and the main module directory (when a fakecc.mod was
 * found) is scanned recursively.  Reads each dependency's own fakecc.mod,
 * applies replace/exclude, and stores one selected version per module path
 * in ctx->modules.  Returns 0 on success. */
int pkg_ctx_resolve_modules(PkgContext *ctx, const char *const *files,
                            int nfiles);

/* Longest-prefix lookup in the build list; NULL when the path is not part
 * of the selected module set. */
const PkgModule *pkg_find_module(const PkgContext *ctx, const char *mpath);
/* Major version encoded in a `/vN` suffix, or 0 when there is none. */
int pkg_module_major(const char *mpath);
/* Module path with a trailing /vN removed (the repository-level path). */
char *pkg_module_repo_path(const char *mpath);

/* `fakecc mod <tidy|graph|verify|download|list>`; argv[0] is the subcommand.
 * Returns a process exit code. */
int pkg_mod_command(PkgContext *ctx, int argc, char **argv);

/* `fakecc get <module>[@<version>|@latest] [-u]`: update fakecc.mod, then
 * download what it now requires.  Returns a process exit code. */
int pkg_get_command(PkgContext *ctx, int argc, char **argv);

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
/* Look up by (import path, module version): an import of the same path at a
 * different version is a different Package, never a silent cache hit. */
Package *pkg_find_path_ver(const PkgContext *ctx, const char *path,
                           const char *version);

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

/* Clone a StructDef and recursively clone any nested struct member types
 * defined in `pkg` into `dst`. */
void pkg_clone_struct_from_pkg(StructRegistry *dst, const Package *pkg,
                               const StructDef *src);

/* Clone a typedef (and any referenced struct) into `tu`. Idempotent if the
 * local typedef already matches; dies on conflicting redefinition. */
void pkg_import_typedef(TranslationUnit *tu, const char *name, const Type *src,
                        const Package *pkg);

/* Suggest which package exports `name` (for "did you mean?" diagnostics).
 * Searches loaded packages only. Returns package name or NULL. */
const char *pkg_suggest_export(const PkgContext *ctx, const char *name);
/* Every supported source in a package directory, sorted by name.  Caller frees
 * the array and each element.  *n_out is set even on failure. */
char **pkg_list_sources(const char *dir, size_t *n_out);

#endif /* FAKECC_PKG_H */
