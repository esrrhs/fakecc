#include "fakecc/codegen.h"
#include "fakecc/common.h"
#include "fakecc/emit.h"
#include "fakecc/iasm.h"
#include "fakecc/as_nasm.h"
#include "fakecc/ir.h"
#include "fakecc/ldscript.h"
#include "fakecc/lexer.h"
#include "fakecc/macho.h"
#include "fakecc/opt.h"
#include "fakecc/parser.h"
#include "fakecc/pkg.h"
#include "fakecc/sema.h"
#include "fakecc/sha256.h"
#include "fakecc/target.h"
#include "fakecc/token.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(_WIN32) && !defined(FAKECC_SELFHOST)
#include <direct.h>
#include <process.h>
#define rt_mkdir_one(p) _mkdir(p)
#define rt_getpid() ((unsigned long)_getpid())
#else
#if !defined(FAKECC_SELFHOST)
#include <unistd.h>
#define rt_getpid() ((unsigned long)getpid())
#endif
#define rt_mkdir_one(p) mkdir((p), 0755)
#endif

/* Leak detection is off only for a real ASan build.
 * `defined(__has_feature)` is true for every Clang run, and macOS `gcc` is
 * Clang, so that test pulled this function into v0/main.c and failed the
 * bootstrap source sync.  GCC sets `__SANITIZE_ADDRESS__`; Clang reports
 * `__has_feature(address_sanitizer)`.  Neither is set by `cc -E`. */
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define FAKECC_ASAN 1
#  endif
#endif
#ifdef __SANITIZE_ADDRESS__
#  define FAKECC_ASAN 1
#endif
#ifdef FAKECC_ASAN
const char *__asan_default_options(void) {
    return "detect_leaks=0";
}
#undef FAKECC_ASAN
#endif

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "fakecc: cannot open '%s'\n", path);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *buf = malloc((size_t)size + 1);
    if (!buf) {
        fprintf(stderr, "fakecc: out of memory\n");
        exit(1);
    }
    size_t nread = fread(buf, 1, (size_t)size, f);
    buf[nread] = '\0';
    fclose(f);
    return buf;
}

/* Lex + parse one source file into `tu` (sema/codegen happen later).
 * Returns FAKECC_OK / FAKECC_ERR; on error the CLI should exit. */
static int parse_source(const char *source, const char *filename,
                        TranslationUnit *tu, PkgContext *pkg) {
    TokenArray tokens;
    token_array_init(&tokens);
    if (lex(source, filename, &tokens) != FAKECC_OK) {
        token_array_free(&tokens);
        return FAKECC_ERR;
    }
    tu_init(tu);
    int rc = parse_in_pkg(&tokens, tu, pkg);
    token_array_free(&tokens);
    return rc;
}

/* Sema → IR → opt → codegen for an already-parsed TU. */
static int lower_tu(TranslationUnit *tu, const char *filename,
                    EmitModule *out, int opt_level, int want_debug,
                    PkgContext *pkg) {
    if (sema_check_in_pkg(tu, 0, pkg) != FAKECC_OK)
        return FAKECC_ERR;

    if (sema_has_errors())
        return FAKECC_ERR;

    IRModule ir;
    ir_module_init(&ir);
    if (ir_generate(tu, &ir, opt_level == 0) != FAKECC_OK) {
        ir_module_free(&ir);
        return FAKECC_ERR;
    }

    opt(&ir, opt_level, want_debug);

    emit_module_init(out);
    if (want_debug)
        out->dbg_tu_name = xstrdup(filename);
    codegen(&ir, out, want_debug);

    ir_module_free(&ir);
    if (fakecc_had_error())
        return FAKECC_ERR;
    return FAKECC_OK;
}

static void module_free(EmitModule *m) {
    emit_module_free(m);
}

static void usage(void) {
    fprintf(stderr,
            "usage: fakecc [-c] [-shared] [-g] [-O0|-O1|-O2|-O3] [-mcmodel=small|kernel]\n"
            "              [--image-base=ADDR] [--kernel-multiboot]\n"
            "              [-T script|--script=path]\n"
            "              [-mavx|-mno-avx] [-mavx512f|-mno-avx512f]\n"
            "              [-nostdlib] [-nodefaultlibs]\n"
            "              [-f bin|-f elf64] [-LDIR]... [-lLIB]...\n"
            "              <input.c|.cpp|.cc|.cxx|.C|.S|.asm|.o...> -o <output>\n"
            "  -f bin          NASM-syntax .asm → flat binary (ORG/BITS; ap_tramp)\n"
            "  -f elf64        NASM-syntax .asm → ET_REL (boot.asm mixed bits)\n"
            "  (default)       link builtin runtime/ (freestanding; no DT_NEEDED)\n"
            "  -shared         produce a shared library (.so, or a DLL on Windows)\n"
            "  -rdynamic, --export-dynamic\n"
            "                  export defined global symbols in dynamic ELF executables\n"
            "  -g              emit DWARF debug info (line numbers, variables);\n"
            "                  independent of -O, never changes generated code\n"
            "  -O0             keep locals in memory (skip SSA promotion)\n"
            "  -O1             default: SSA promotion + folding + DCE\n"
            "  -mcmodel=small  default x86_64 small code model\n"
            "  -mcmodel=kernel x86_64 kernel / higher-half code model\n"
            "  --image-base=A  static ELF link base (default 0x400000 = USER_VMA; S1)\n"
"  --kernel-multiboot  fakeos S1+S2: dual-segment higher-half + Multiboot ELF32\n"
            "  -T script / --script=path\n"
            "                  fakeos S1: subset GNU ld script (boot/linker.ld or\n"
            "                  user/user.ld); configures --kernel-multiboot /\n"
            "                  --image-base from parsed constants\n"
            "  -mno-avx        pass 32-byte vectors in memory (gcc -mno-avx)\n"
            "  -mavx           default: 32-byte vectors in one YMM\n"
            "  -mavx512f       pass 64-byte vectors in one ZMM (gcc -mavx512f)\n"
            "  -mno-avx512f    default: 64-byte vectors in memory\n"
            "  -nostdlib       do not link builtin runtime/; use -l for system libs\n"
            "  -lLIB           link libLIB.so (ELF), libLIB.dylib (Mach-O), or on\n"
            "                  Windows a static/import library (libLIB.dll.a, ...)\n"
            "  -l:NAME         link against exact soname or archive filename NAME\n"
            "  -LDIR           add DIR to the shared-library search path\n"
            "                  (link-time check for -l; also DT_RUNPATH)\n"
            "  -nodefaultlibs  accepted for compatibility (default already skips libc)\n"
            "  --target=T      code generation target: x86_64-linux (default on\n"
            "                  Linux hosts), arm64-macos (default on Apple Silicon),\n"
            "                  or x86_64-windows (default on Windows; also\n"
            "                  x86_64-pc-windows-msvc, x86_64-w64-mingw32, ...)\n"
            "  --pkg-cache=DIR Go-style module cache (default $FAKECC_MODCACHE or\n"
            "                  ~/.fakecc/pkg/mod)\n"
            "  --offline       never fetch remote packages (cache/local only)\n"
            "  --modfile=PATH  read module/require/replace rules (default: find\n"
            "                  fakecc.mod in this directory or a parent)\n"
            "  --mod=MODE      readonly (never rewrite fakecc.mod/fakecc.sum)\n"
            "                  or mod (the default: update them when needed)\n"
            "  FAKECC_RT       override path to the runtime/ directory\n"
            "  FAKECC_PKG      colon-separated package search path\n"
            "  FAKECC_MODCACHE module cache root for remote imports\n"
            "  FAKECC_PKG_OFFLINE  disable network fetching\n"
            "\n"
            "module commands:\n"
            "  fakecc mod <tidy|graph|list|verify|download>\n"
            "  fakecc get <module>[@<version>|@latest] [-u]\n");
    exit(1);
}

static int ends_with(const char *s, const char *suf) {
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

/* Relocatable object inputs: ELF/Mach-O use .o; Windows COFF uses .obj too. */
static int is_obj_input(const char *s) {
    return ends_with(s, ".o") || ends_with(s, ".obj");
}

/* Gas-subset assembly (fakeos S3). */
static int is_asm_input(const char *s) {
    return ends_with(s, ".S") || ends_with(s, ".s")
        || ends_with(s, ".fakecc.S");
}

/* Windows link inputs that are archives, import libraries, or DLLs.
 * ELF/Mach-O keep treating a stray .a as a source path (they have no
 * archive reader on this path). */
static int is_pe_lib_input(const char *s) {
    if (target_current()->objfmt != TARGET_OBJFMT_PE) return 0;
    return ends_with(s, ".dll.a") || ends_with(s, ".a")
        || ends_with(s, ".lib") || ends_with(s, ".dll");
}

/* -l on Windows keeps the stem, or ":filename" for an exact archive name.
 * ELF/Mach-O still go through soname_from_l. */
static char *pe_needed_from_l(const char *arg) {
    if (!arg || !*arg) {
        fprintf(stderr, "fakecc: -l requires a library name\n");
        exit(1);
    }
    return xstrdup(arg);
}

static int is_system_soname(const char *soname) {
    return strcmp(soname, "libc.so.6") == 0
        || strcmp(soname, "libm.so.6") == 0
        || strcmp(soname, "libdl.so.2") == 0
        || strcmp(soname, "libpthread.so.0") == 0
        || strcmp(soname, "libSystem.B.dylib") == 0;
}

/* Map a -l argument to a DT_NEEDED/LC_LOAD_DYLIB soname string (caller frees).
 * On Mach-O targets, use .dylib extension; on ELF, use .so. */
static char *soname_from_l(const char *arg, int is_macho) {
    if (!arg || !*arg) {
        fprintf(stderr, "fakecc: -l requires a library name\n");
        exit(1);
    }
    if (arg[0] == ':')
        return xstrdup(arg + 1);
    /* Common system library sonames — platform-specific. */
    if (is_macho) {
        /* macOS: libSystem.B.dylib covers libc, libm, libpthread, libdl. */
        if (strcmp(arg, "c") == 0) return xstrdup("libSystem.B.dylib");
        if (strcmp(arg, "m") == 0) return xstrdup("libSystem.B.dylib");
        if (strcmp(arg, "dl") == 0) return xstrdup("libSystem.B.dylib");
        if (strcmp(arg, "pthread") == 0) return xstrdup("libSystem.B.dylib");
    } else {
        /* Linux: glibc ABI sonames. */
        if (strcmp(arg, "c") == 0) return xstrdup("libc.so.6");
        if (strcmp(arg, "m") == 0) return xstrdup("libm.so.6");
        if (strcmp(arg, "dl") == 0) return xstrdup("libdl.so.2");
        if (strcmp(arg, "pthread") == 0) return xstrdup("libpthread.so.0");
    }
    {
        size_t n = strlen(arg);
        const char *ext = is_macho ? ".dylib" : ".so";
        size_t ext_len = strlen(ext);
        char *s = malloc(3 + n + ext_len + 1);
        if (!s) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
        memcpy(s, "lib", 3);
        memcpy(s + 3, arg, n);
        memcpy(s + 3 + n, ext, ext_len + 1);
        return s;
    }
}

static char *soname_from_so_path(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/') base = p + 1;
    return xstrdup(base);
}

/* Directory containing path ("" for basename-only). Caller frees. */
static char *dir_of(const char *path) {
    const char *slash = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    if (!slash) return xstrdup(".");
    if (slash == path) return xstrdup("/");
    /* "C:\file" — the parent is the drive root, not "C:". */
    if ((size_t)(slash - path) == 2 && path[1] == ':') {
        char *d = malloc(4);
        if (!d) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
        d[0] = path[0]; d[1] = ':'; d[2] = '\\'; d[3] = '\0';
        return d;
    }
    {
        size_t n = (size_t)(slash - path);
        char *d = malloc(n + 1);
        if (!d) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
        memcpy(d, path, n);
        d[n] = '\0';
        return d;
    }
}

static void paths_add(char ***paths, int *n, const char *dir) {
    for (int i = 0; i < *n; i++)
        if (strcmp((*paths)[i], dir) == 0) return;
    *paths = realloc(*paths, ((size_t)*n + 1) * sizeof(char *));
    if (!*paths) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
    (*paths)[(*n)++] = xstrdup(dir);
}

/* True if DIR/SONAME exists as a regular readable file. */
static int lib_in_dir(const char *dir, const char *soname) {
    size_t nd = strlen(dir), ns = strlen(soname);
    char *path = malloc(nd + 1 + ns + 1);
    if (!path) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
    memcpy(path, dir, nd);
    path[nd] = '/';
    memcpy(path + nd + 1, soname, ns + 1);
    FILE *f = fopen(path, "rb");
    int ok = f != NULL;
    if (f) fclose(f);
    free(path);
    return ok;
}

/* For non-system -l libs, require a hit in one of the -L dirs when any
 * -L was given (gcc-like "cannot find -lfoo"). */
static void require_libs_found(char **needed, int num_needed,
                               char **lib_paths, int num_lib_paths) {
    if (num_lib_paths == 0) return;
    for (int i = 0; i < num_needed; i++) {
        if (is_system_soname(needed[i])) continue;
        int found = 0;
        for (int d = 0; d < num_lib_paths; d++) {
            if (lib_in_dir(lib_paths[d], needed[i])) { found = 1; break; }
        }
        if (!found) {
            fprintf(stderr, "fakecc: cannot find -l library '%s'\n", needed[i]);
            exit(1);
        }
    }
}

static int file_readable(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static char *path_join(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    int slash = (na > 0 && a[na - 1] != '/');
    char *p = malloc(na + (size_t)slash + nb + 1);
    if (!p) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
    memcpy(p, a, na);
    if (slash) p[na++] = '/';
    memcpy(p + na, b, nb + 1);
    return p;
}

/* Locate -l NAME (or a name given directly with -l:) among the search dirs.
 * Returns a malloc'd path, or NULL when nothing of that name is there. */
static char *find_lib_file(const char *soname, char **lib_paths,
                           int num_lib_paths) {
    if (strchr(soname, '/'))
        return file_readable(soname) ? xstrdup(soname) : NULL;
    for (int d = 0; d < num_lib_paths; d++) {
        char *path = path_join(lib_paths[d], soname);
        if (file_readable(path)) return path;
        free(path);
    }
    return NULL;
}

/* Tell the Mach-O backend about every dylib named on the command line: its
 * install name and the symbols it exports.  This has to run before any code
 * is generated, because codegen decides whether a call it cannot see is legal
 * by asking whether some registered library supplies the name -- and the
 * alternative to knowing is refusing every one of them.
 *
 * A library that does not parse as Mach-O (an ELF .so, say) is skipped rather
 * than diagnosed: the ELF side of the linker has never needed this table. */
static void register_aux_dylibs(char **needed, int num_needed,
                                char **lib_paths, int num_lib_paths) {
    if (target_current()->objfmt != TARGET_OBJFMT_MACHO) return;
    for (int i = 0; i < num_needed; i++) {
        /* libSystem is already covered by the static list in emit.c. */
        if (is_system_soname(needed[i])) continue;
        char *path = find_lib_file(needed[i], lib_paths, num_lib_paths);
        if (!path) continue;
        char *iname = NULL;
        char **syms = NULL;
        size_t nsyms = 0;
        if (macho_read_dylib(path, &iname, &syms, &nsyms) == 0)
            emit_aux_lib_add(iname, syms, nsyms);
        free(path);
    }
}

/* Builtin freestanding runtime: one package, directory runtime/. */
static const char *rt_pkg_name(void) { return "runtime"; }

/* Locate runtime/: FAKECC_RT, ./runtime, <argv0-dir>/runtime, <argv0-dir>/../runtime. */
static char *find_rt_dir(const char *argv0) {
    const char *env = getenv("FAKECC_RT");
    if (env && env[0]) {
        char *probe = path_join(env, "string.c");
        int ok = file_readable(probe);
        free(probe);
        if (ok) return xstrdup(env);
    }
    if (file_readable("runtime/string.c")) return xstrdup("runtime");

    char *basedir = dir_of(argv0);
    {
        char *cand = path_join(basedir, "runtime");
        char *probe = path_join(cand, "string.c");
        int ok = file_readable(probe);
        free(probe);
        if (ok) {
            free(basedir);
            return cand;
        }
        free(cand);
    }
    {
        char *cand = path_join(basedir, "../runtime");
        char *probe = path_join(cand, "string.c");
        int ok = file_readable(probe);
        free(probe);
        if (ok) {
            free(basedir);
            return cand;
        }
        free(cand);
    }
    {
        char *cand = path_join(basedir, "../share/fakecc/runtime");
        char *probe = path_join(cand, "string.c");
        int ok = file_readable(probe);
        free(probe);
        if (ok) {
            free(basedir);
            return cand;
        }
        free(cand);
    }
    free(basedir);
    return NULL;
}

/* --- compile cache for the builtin runtime --------------------------------
 *
 * Phase 3 lowers every runtime module from source on every single
 * invocation: 16 files, 5409 lines, ~262 of the ~277 ms one small case
 * costs, on every target, because this path is shared by all of them.
 * Cache the lowered modules as object files and read them back.
 *
 * The key covers everything that can change the bytes: the target triple,
 * the optimization level, whether debug info is on, the compiler's own
 * binary (a codegen change makes it a different compiler) and the runtime
 * sources.  When any of those cannot be read the cache turns off instead of
 * guessing -- a stale runtime is a silent miscompile, and 262 ms is not
 * worth that risk.  FAKECC_RTCACHE=0 disables it, FAKECC_RTCACHE=<dir>
 * names the directory.
 */
static char *rt_cache_base(void) {
    const char *env = getenv("FAKECC_RTCACHE");
    if (env && env[0]) return strcmp(env, "0") == 0 ? NULL : xstrdup(env);
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0]) return path_join(xdg, "fakecc");
    const char *home = getenv("HOME");
#if defined(_WIN32)
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (home && home[0]) {
        char *a = path_join(home, ".cache");
        char *b = path_join(a, "fakecc");
        free(a);
        return b;
    }
    return NULL;
}

/* Create every missing component.  mkdir failing because the component is
 * already there is the common case and is not an error; anything else just
 * leaves the directory absent, which the read/write path below treats as a
 * cache miss.  No errno: the self-hosted build has no <errno.h>. */
static int rt_mkdir_p(const char *path) {
    char *copy = xstrdup(path);
    size_t n = strlen(copy);
    for (size_t i = 1; i <= n; i++) {
        if (copy[i] != '/' && copy[i] != '\\' && copy[i] != '\0') continue;
        char save = copy[i];
        copy[i] = '\0';
        if (copy[0]) rt_mkdir_one(copy);
        copy[i] = save;
    }
    free(copy);
    return 1;
}

/* Absolute path of the running compiler, or NULL when argv[0] does not
 * resolve to a file.  Without it there is nothing to fingerprint the
 * compiler with, so the cache stays off. */
static char *rt_self_path(const char *argv0) {
    if (!argv0 || !argv0[0]) return NULL;
    int has_sep = 0;
    for (const char *q = argv0; *q; q++)
        if (*q == '/' || *q == '\\') has_sep = 1;
    if (has_sep) {
        if (file_readable(argv0)) return xstrdup(argv0);
#if defined(_WIN32)
        if (!ends_with(argv0, ".exe")) {
            char *with_exe = malloc(strlen(argv0) + 5);
            if (with_exe) {
                sprintf(with_exe, "%s.exe", argv0);
                if (file_readable(with_exe)) return with_exe;
                free(with_exe);
            }
        }
#endif
        return NULL;
    }
    const char *path = getenv("PATH");
    if (!path || !path[0]) return NULL;
    char *copy = xstrdup(path);
    char *p = copy;
    char *found = NULL;
#if defined(_WIN32)
    const char sep = ';';
#else
    const char sep = ':';
#endif
    while (*p) {
        char *colon = strchr(p, sep);
        if (colon) *colon = '\0';
        if (*p) {
            char *cand = path_join(p, argv0);
            if (file_readable(cand)) { found = cand; break; }
#if defined(_WIN32)
            if (!ends_with(cand, ".exe")) {
                char *with_exe = malloc(strlen(cand) + 5);
                if (with_exe) {
                    sprintf(with_exe, "%s.exe", cand);
                    if (file_readable(with_exe)) {
                        free(cand);
                        found = with_exe;
                        break;
                    }
                    free(with_exe);
                }
            }
#endif
            free(cand);
        }
        if (!colon) break;
        p = colon + 1;
    }
    free(copy);
    return found;
}

static void rt_hash_file(SHA256Ctx *c, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha256_update(c, buf, n);
    fclose(f);
}

/* Fingerprint the compiler binary in O(1) time instead of SHA-256 hashing
 * tens of megabytes of debug/sanitizer sections on every link invocation.
 * Host builds hash stat metadata (size, mtime with sub-second precision where
 * available, inode on POSIX) plus 4 KB head/middle/tail samples (covering
 * ELF/Mach-O/PE headers, UUID/TimeDateStamp, and tail metadata).  Self-hosted
 * builds lack struct stat in fakeinc and are small/uninstrumented, so they
 * fall back to hashing the whole file. */
static void rt_hash_self(SHA256Ctx *c, const char *path) {
#if !defined(FAKECC_SELFHOST)
#if defined(_WIN32)
    struct _stat64 st;
    int have_st = (_stat64(path, &st) == 0);
#else
    struct stat st;
    int have_st = (stat(path, &st) == 0);
#endif
    if (have_st) {
        int64_t fsz = (int64_t)st.st_size;
        int64_t mtime = (int64_t)st.st_mtime;
        int64_t ctime = (int64_t)st.st_ctime;
        sha256_update(c, &fsz, sizeof fsz);
        sha256_update(c, &mtime, sizeof mtime);
        sha256_update(c, &ctime, sizeof ctime);
#if !defined(_WIN32)
        uint64_t ino = (uint64_t)st.st_ino;
        sha256_update(c, &ino, sizeof ino);
#endif
        FILE *f = fopen(path, "rb");
        if (f) {
            char buf[4096];
            size_t n = fread(buf, 1, sizeof buf, f);
            if (n > 0) sha256_update(c, buf, n);
            if (fsz > (int64_t)(sizeof buf * 2)) {
                int64_t mid = fsz / 2 - (int64_t)(sizeof buf / 2);
#if defined(_WIN32)
                int ok = (_fseeki64(f, mid, SEEK_SET) == 0);
#else
                int ok = (fseek(f, (long)mid, SEEK_SET) == 0);
#endif
                if (ok) {
                    n = fread(buf, 1, sizeof buf, f);
                    if (n > 0) sha256_update(c, buf, n);
                }
            }
            if (fsz > (int64_t)sizeof buf) {
#if defined(_WIN32)
                int ok = (_fseeki64(f, -(int64_t)sizeof buf, SEEK_END) == 0);
#else
                int ok = (fseek(f, -(long)sizeof buf, SEEK_END) == 0);
#endif
                if (ok) {
                    n = fread(buf, 1, sizeof buf, f);
                    if (n > 0) sha256_update(c, buf, n);
                }
            }
            fclose(f);
        }
        return;
    }
#endif
    rt_hash_file(c, path);
}

/* Hash a NUL-terminated string, used for both flags and file contents. */
static void rt_hash_str(SHA256Ctx *c, const char *s) {
    sha256_update(c, s, strlen(s));
    sha256_update(c, "\x1f", 1);
}

/* Fills key with 16 hex digits + NUL; returns 0 when the fingerprint cannot
 * be computed. */
static int rt_cache_key(int argc, char **argv, const char *rt_dir,
                        int opt_level, int want_debug, int multi_tu,
                        int rt_alloc, int arm64_link_runtime, char *key) {
    char *self = rt_self_path(argv[0]);
    if (!self) return 0;
    SHA256Ctx c;
    sha256_init(&c);
    const TargetDesc *t = target_current();
    rt_hash_str(&c, t->triple);
    sha256_update(&c, &opt_level, sizeof opt_level);
    sha256_update(&c, &want_debug, sizeof want_debug);
    sha256_update(&c, &multi_tu, sizeof multi_tu);
    sha256_update(&c, &rt_alloc, sizeof rt_alloc);
    sha256_update(&c, &arm64_link_runtime, sizeof arm64_link_runtime);
    rt_hash_self(&c, self);
    free(self);

    /* The switches below are globals read during codegen, so each one can
     * change the bytes of a runtime module. */
    sha256_update(&c, &g_instrument_functions, sizeof g_instrument_functions);
    sha256_update(&c, &g_no_builtin, sizeof g_no_builtin);
    sha256_update(&c, &g_sanitize_address, sizeof g_sanitize_address);
    sha256_update(&c, &g_no_avx, sizeof g_no_avx);
    sha256_update(&c, &g_avx512f, sizeof g_avx512f);

    /* Catch-all: every remaining flag, so a switch added later that this
     * list does not know about still gets a fresh directory.  The output
     * path and the input files are left out on purpose -- the output name
     * differs for every case in a suite and would empty the cache, and the
     * inputs cannot reach runtime codegen (their *number* can, which is
     * what multi_tu above records). */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') continue;                  /* positional input */
        if (a[1] == 'o') {                          /* -o path / -opath */
            if (a[2] == '\0' && i + 1 < argc) i++;
            continue;
        }
        if (a[1] == 'O') continue;                  /* folded into opt_level */
        rt_hash_str(&c, a);
    }

    size_t n = 0;
    char **names = pkg_list_sources(rt_dir, &n);
    if (!names) return 0;
    for (size_t i = 0; i < n; i++) {
        rt_hash_str(&c, names[i]);
        char *src = path_join(rt_dir, names[i]);
        rt_hash_file(&c, src);
        free(src);
        free(names[i]);
    }
    free(names);
    unsigned char d[SHA256_DIGEST_LEN];
    sha256_final(&c, d);
    for (int i = 0; i < 8; i++) snprintf(key + i * 2, 3, "%02x", d[i]);
    key[16] = '\0';
    return 1;
}

/* FAKECC_PKG is a colon-separated list of package-root directories. */
static void add_pkg_env_paths(PkgContext *ctx) {
    const char *env = getenv("FAKECC_PKG");
    if (!env || !env[0]) return;
    char *copy = xstrdup(env);
    char *p = copy;
    while (*p) {
        char *sep = NULL;
        char *q;
        for (q = p; *q; q++) {
            /* A Windows drive prefix is "C:".  That colon is not a separator.
             * ';' is the native PATH separator and is accepted as well. */
            if (*q == ';') { sep = q; break; }
#if defined(_WIN32)
            if (*q == ':' && q != p + 1) { sep = q; break; }
#else
            if (*q == ':') { sep = q; break; }
#endif
        }
        if (sep) *sep = '\0';
        if (*p) pkg_ctx_add_path(ctx, p);
        if (!sep) break;
        p = sep + 1;
    }
    free(copy);
}

/* Walk up from the working directory looking for fakecc.mod, the same way
 * Go locates go.mod.  Relative ".." segments keep this libc-free. */
static char *find_modfile_upwards(void) {
    char prefix[512] = ".";
    for (int i = 0; i < 16; i++) {
        size_t n = strlen(prefix);
        char *cand = xmalloc(n + 16);
        snprintf(cand, n + 16, "%s/fakecc.mod", prefix);
        FILE *f = fopen(cand, "rb");
        if (f) { fclose(f); return cand; }
        free(cand);
        if (n + 4 >= sizeof(prefix)) break;
        prefix[n] = '/';
        prefix[n + 1] = '.';
        prefix[n + 2] = '.';
        prefix[n + 3] = '\0';
    }
    return NULL;
}

/* `fakecc mod ...`: module maintenance, which takes no source inputs. */
/* `fakecc get` shares the module setup with `fakecc mod`, then edits the
 * module file and downloads what it now requires. */
static int run_get_subcommand(int argc, char **argv) {
    PkgContext pkg;
    pkg_ctx_init(&pkg);
    add_pkg_env_paths(&pkg);
    const char *explicit_modfile = NULL;
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--pkg-cache=", 12) == 0)
            pkg_ctx_set_cache_dir(&pkg, argv[i] + 12);
        else if (strncmp(argv[i], "--modfile=", 10) == 0)
            explicit_modfile = argv[i] + 10;
        else if (strcmp(argv[i], "--offline") == 0)
            pkg_ctx_set_offline(&pkg, 1);
        else if (strncmp(argv[i], "--mod=", 6) == 0
                 && strcmp(argv[i] + 6, "readonly") == 0)
            pkg.mod_readonly = 1;
    }
    const char *cache_env = getenv("FAKECC_MODCACHE");
    if (cache_env && cache_env[0]) pkg_ctx_set_cache_dir(&pkg, cache_env);
    if (getenv("FAKECC_PKG_OFFLINE")) pkg_ctx_set_offline(&pkg, 1);

    char *modfile = explicit_modfile ? xstrdup(explicit_modfile)
                                     : find_modfile_upwards();
    if (!modfile) {
        fprintf(stderr, "fakecc get: no fakecc.mod found\n");
        pkg_ctx_free(&pkg);
        return 1;
    }
    if (pkg_ctx_load_modfile(&pkg, modfile) != 0) {
        fprintf(stderr, "fakecc get: cannot read '%s'\n", modfile);
        free(modfile);
        pkg_ctx_free(&pkg);
        return 1;
    }
    char *mdir = dir_of(modfile);
    size_t sn = strlen(mdir) + 16;
    char *sum = xmalloc(sn);
    snprintf(sum, sn, "%s/fakecc.sum", mdir);
    free(mdir);
    free(modfile);
    pkg.sum_path = sum;

    char *args[16];
    int nargs = 0;
    for (int i = 0; i < argc && nargs < 16; i++) {
        if (strncmp(argv[i], "--", 2) == 0) continue;
        args[nargs++] = argv[i];
    }
    int rc = pkg_get_command(&pkg, nargs, args);
    pkg_ctx_free(&pkg);
    return rc;
}

static int run_mod_subcommand(int argc, char **argv) {
    PkgContext pkg;
    pkg_ctx_init(&pkg);
    add_pkg_env_paths(&pkg);
    const char *explicit_modfile = NULL;
    for (int i = 0; i < argc; i++) {
        if (strncmp(argv[i], "--pkg-cache=", 12) == 0)
            pkg_ctx_set_cache_dir(&pkg, argv[i] + 12);
        else if (strncmp(argv[i], "--modfile=", 10) == 0)
            explicit_modfile = argv[i] + 10;
        else if (strcmp(argv[i], "--offline") == 0)
            pkg_ctx_set_offline(&pkg, 1);
        else if (strncmp(argv[i], "--mod=", 6) == 0
                 && strcmp(argv[i] + 6, "readonly") == 0)
            pkg.mod_readonly = 1;
    }
    const char *cache_env = getenv("FAKECC_MODCACHE");
    if (cache_env && cache_env[0]) pkg_ctx_set_cache_dir(&pkg, cache_env);
    if (getenv("FAKECC_PKG_OFFLINE")) pkg_ctx_set_offline(&pkg, 1);

    char *modfile = explicit_modfile ? xstrdup(explicit_modfile)
                                     : find_modfile_upwards();
    if (!modfile) {
        fprintf(stderr, "fakecc mod: no fakecc.mod found\n");
        pkg_ctx_free(&pkg);
        return 1;
    }
    if (pkg_ctx_load_modfile(&pkg, modfile) != 0) {
        fprintf(stderr, "fakecc mod: cannot read '%s'\n", modfile);
        free(modfile);
        pkg_ctx_free(&pkg);
        return 1;
    }
    char *mdir = dir_of(modfile);
    size_t sn = strlen(mdir) + 16;
    char *sum = xmalloc(sn);
    snprintf(sum, sn, "%s/fakecc.sum", mdir);
    free(mdir);
    free(modfile);
    pkg.sum_path = sum;
    /* Module commands work on the whole module, not one file. */
    pkg.mod_scan_dir = 1;

    /* Keep the subcommand and its non-option arguments only. */
    char *sub[8];
    int nsub = 0;
    for (int i = 0; i < argc && nsub < 8; i++) {
        if (argv[i][0] == '-' && argv[i][1] == '-') continue;
        sub[nsub++] = argv[i];
    }
    if (nsub == 0) {
        fprintf(stderr,
                "usage: fakecc mod <tidy|graph|list|verify|download>\n");
        pkg_ctx_free(&pkg);
        return 2;
    }
    if (pkg_ctx_resolve_modules(&pkg, NULL, 0) != FAKECC_OK) {
        pkg_ctx_free(&pkg);
        return 1;
    }
    int rc = pkg_mod_command(&pkg, nsub, sub);
    pkg_ctx_free(&pkg);
    return rc;
}

int main(int argc, char **argv) {
    int compile_only = 0;
    int nasm_fmt = -1; /* -1 unset, 0=bin, 1=elf64 */
    int is_shared = 0;
    int export_dynamic = 0;
    int nodefaultlibs = 0;
    int nostdlib = 0;
    int kernel_multiboot = 0;
    const char *ld_script = NULL;
    int want_debug = 0;
    int opt_level = 1;
    const char *output_path = NULL;
    const char **inputs = NULL;
    int ninputs = 0;
    char **needed = NULL;
    int num_needed = 0;
    char **lib_paths = NULL;
    int num_lib_paths = 0;
    const char *target_arg = NULL;   /* explicit --target value, or host default */
    int x86_vec_enable = 0;          /* -mavx / -mavx512f explicitly requested */
    const char *cli_cache = NULL;    /* --pkg-cache=DIR */
    const char *cli_modfile = NULL;  /* --modfile=PATH */
    const char *cli_mod = NULL;      /* --mod=MODE */
    int cli_offline = 0;             /* --offline */

    /* `fakecc mod ...` is a maintenance command, not a compile: dispatch it
     * before the compile driver's argument checks. */
    if (argc >= 2 && strcmp(argv[1], "mod") == 0)
        return run_mod_subcommand(argc - 2, argv + 2);
    if (argc >= 2 && strcmp(argv[1], "get") == 0)
        return run_get_subcommand(argc - 2, argv + 2);

    /* Pre-scan for --target so library name resolution (-l, .so/.dylib) can be
     * target-aware before the main argument parsing loop. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--target") == 0 ||
            strcmp(argv[i], "-target") == 0) {
            if (i + 1 < argc) target_arg = argv[i + 1];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target_arg = argv[i] + 9;
        } else if (strncmp(argv[i], "-target=", 8) == 0) {
            target_arg = argv[i] + 8;
        }
    }
    /* Resolve target early for library extension selection. */
    const TargetDesc *target;
    if (target_arg) {
        target = target_parse(target_arg);
        if (!target) {
            /* S4: do not hard-fail on Makefile /flags probing with an unknown
             * triple — fall back to the host default so single-backend and
             * embedded /etc/fakecc.flags stay usable. */
            fprintf(stderr,
                    "fakecc: warning: unrecognized target triple '%s' "
                    "(supported: x86_64-linux, arm64-macos, x86_64-windows); "
                    "using host default\n",
                    target_arg);
            target = target_default();
        }
    } else {
        target = target_default();
    }
    target_set_current(target);
    int is_macho = (target->objfmt == TARGET_OBJFMT_MACHO);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0) {
            compile_only = 1;
        } else if (strncmp(argv[i], "--pkg-cache=", 12) == 0) {
            cli_cache = argv[i] + 12;
        } else if (strcmp(argv[i], "--offline") == 0) {
            cli_offline = 1;
        } else if (strncmp(argv[i], "--modfile=", 10) == 0) {
            cli_modfile = argv[i] + 10;
        } else if (strncmp(argv[i], "--mod=", 6) == 0) {
            cli_mod = argv[i] + 6;
        } else if (strcmp(argv[i], "-f") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "fakecc: -f needs an argument\n");
                exit(1);
            }
            i++;
            if (strcmp(argv[i], "bin") == 0) nasm_fmt = 0;
            else if (strcmp(argv[i], "elf64") == 0) nasm_fmt = 1;
            else {
                fprintf(stderr, "fakecc: unsupported -f %s (use bin or elf64)\n", argv[i]);
                exit(1);
            }
        } else if ((strcmp(argv[i], "-fbin") == 0) || (strcmp(argv[i], "-felf64") == 0)) {
            nasm_fmt = (argv[i][2] == 'b') ? 0 : 1;
        } else if (strcmp(argv[i], "-shared") == 0) {
            is_shared = 1;
        } else if (strcmp(argv[i], "-rdynamic") == 0
                   || strcmp(argv[i], "--export-dynamic") == 0) {
            export_dynamic = 1;
        } else if (strcmp(argv[i], "-nodefaultlibs") == 0) {
            nodefaultlibs = 1;
        } else if (strcmp(argv[i], "-finstrument-functions") == 0) {
            g_instrument_functions = 1;
        } else if (strcmp(argv[i], "-fauto-inc-dec") == 0) {
            codegen_set_auto_inc_dec(1);
        } else if (strcmp(argv[i], "-fno-auto-inc-dec") == 0) {
            codegen_set_auto_inc_dec(0);
        } else if (strcmp(argv[i], "-fprintf-return-value") == 0) {
            opt_set_printf_return_value(1);
        } else if (strcmp(argv[i], "-fno-fprintf-return-value") == 0) {
            opt_set_printf_return_value(0);
        } else if (strcmp(argv[i], "-fstdarg-opt") == 0) {
            opt_set_stdarg_opt(1);
        } else if (strcmp(argv[i], "-fno-stdarg-opt") == 0) {
            opt_set_stdarg_opt(0);
        } else if (strcmp(argv[i], "-fbranch-count-reg") == 0) {
            opt_set_branch_count_reg(1);
        } else if (strcmp(argv[i], "-fno-branch-count-reg") == 0) {
            opt_set_branch_count_reg(0);
        } else if (strcmp(argv[i], "-fbit-tests") == 0) {
            opt_set_bit_tests(1);
        } else if (strcmp(argv[i], "-fno-bit-tests") == 0) {
            opt_set_bit_tests(0);
        } else if (strcmp(argv[i], "-fira-share-spill-slots") == 0) {
            opt_set_ira_share_spill_slots(1);
        } else if (strcmp(argv[i], "-fno-ira-share-spill-slots") == 0) {
            opt_set_ira_share_spill_slots(0);
        } else if (strcmp(argv[i], "-finline") == 0) {
            opt_set_inline(1);
        } else if (strcmp(argv[i], "-fno-inline") == 0) {
            opt_set_inline(0);
        } else if (strcmp(argv[i], "-ftree-builtin-call-dce") == 0) {
            opt_set_tree_builtin_call_dce(1);
        } else if (strcmp(argv[i], "-fno-tree-builtin-call-dce") == 0) {
            opt_set_tree_builtin_call_dce(0);
        } else if (strcmp(argv[i], "-fipa-modref") == 0) {
            opt_set_ipa_modref(1);
        } else if (strcmp(argv[i], "-fno-ipa-modref") == 0) {
            opt_set_ipa_modref(0);
        } else if (strcmp(argv[i], "-fipa-pure-const") == 0) {
            opt_set_ipa_pure_const(1);
        } else if (strcmp(argv[i], "-fno-ipa-pure-const") == 0) {
            opt_set_ipa_pure_const(0);
        } else if (strcmp(argv[i], "-fipa-reference") == 0) {
            opt_set_ipa_reference(1);
        } else if (strcmp(argv[i], "-fno-ipa-reference") == 0) {
            opt_set_ipa_reference(0);
        } else if (strcmp(argv[i], "-fipa-reference-addressable") == 0) {
            opt_set_ipa_reference_addressable(1);
        } else if (strcmp(argv[i], "-fno-ipa-reference-addressable") == 0) {
            opt_set_ipa_reference_addressable(0);
        } else if (strcmp(argv[i], "-fipa-profile") == 0) {
            opt_set_ipa_profile(1);
        } else if (strcmp(argv[i], "-fno-ipa-profile") == 0) {
            opt_set_ipa_profile(0);
        } else if (strcmp(argv[i], "-fshrink-wrap") == 0) {
            opt_set_shrink_wrap(1);
        } else if (strcmp(argv[i], "-fno-shrink-wrap") == 0) {
            opt_set_shrink_wrap(0);
        } else if (strcmp(argv[i], "-fshrink-wrap-separate") == 0) {
            opt_set_shrink_wrap_separate(1);
        } else if (strcmp(argv[i], "-fno-shrink-wrap-separate") == 0) {
            opt_set_shrink_wrap_separate(0);
        } else if (strcmp(argv[i], "-fira-hoist-pressure") == 0) {
            opt_set_ira_hoist_pressure(1);
        } else if (strcmp(argv[i], "-fno-ira-hoist-pressure") == 0) {
            opt_set_ira_hoist_pressure(0);
        } else if (strcmp(argv[i], "-fira-share-save-slots") == 0) {
            opt_set_ira_share_save_slots(1);
        } else if (strcmp(argv[i], "-fno-ira-share-save-slots") == 0) {
            opt_set_ira_share_save_slots(0);
        } else if (strcmp(argv[i], "-fcompare-elim") == 0) {
            opt_set_compare_elim(1);
        } else if (strcmp(argv[i], "-fno-compare-elim") == 0) {
            opt_set_compare_elim(0);
        } else if (strcmp(argv[i], "-fcprop-registers") == 0) {
            opt_set_cprop_registers(1);
        } else if (strcmp(argv[i], "-fno-cprop-registers") == 0) {
            opt_set_cprop_registers(0);
        } else if (strcmp(argv[i], "-fomit-frame-pointer") == 0) {
            opt_set_omit_frame_pointer(1);
        } else if (strcmp(argv[i], "-fno-omit-frame-pointer") == 0) {
            opt_set_omit_frame_pointer(0);
        } else if (strcmp(argv[i], "-fcombine-stack-adjustments") == 0) {
            opt_set_combine_stack_adjustments(1);
        } else if (strcmp(argv[i], "-fno-combine-stack-adjustments") == 0) {
            opt_set_combine_stack_adjustments(0);
        } else if (strcmp(argv[i], "-fdse") == 0) {
            opt_set_dse(1);
        } else if (strcmp(argv[i], "-fno-dse") == 0) {
            opt_set_dse(0);
        } else if (strcmp(argv[i], "-fif-conversion2") == 0) {
            opt_set_if_conversion2(1);
        } else if (strcmp(argv[i], "-fno-if-conversion2") == 0) {
            opt_set_if_conversion2(0);
        } else if (strcmp(argv[i], "-ffold-mem-offsets") == 0) {
            opt_set_fold_mem_offsets(1);
        } else if (strcmp(argv[i], "-fno-fold-mem-offsets") == 0) {
            opt_set_fold_mem_offsets(0);
        } else if (strcmp(argv[i], "-fwrapv") == 0) {
            opt_set_wrapv(1);
        } else if (strcmp(argv[i], "-fno-wrapv") == 0) {
            opt_set_wrapv(0);
        } else if (strcmp(argv[i], "-faggressive-loop-optimizations") == 0) {
            opt_set_aggressive_loop_optimizations(1);
        } else if (strcmp(argv[i], "-fno-aggressive-loop-optimizations") == 0) {
            opt_set_aggressive_loop_optimizations(0);
        } else if (strcmp(argv[i], "-fivopts") == 0) {
            opt_set_ivopts(1);
        } else if (strcmp(argv[i], "-fno-ivopts") == 0) {
            opt_set_ivopts(0);
        } else if (strcmp(argv[i], "-fsplit-wide-types") == 0) {
            opt_set_split_wide_types(1);
        } else if (strcmp(argv[i], "-fno-split-wide-types") == 0) {
            opt_set_split_wide_types(0);
        } else if (strcmp(argv[i], "-fmalloc-dce") == 0 ||
                   strcmp(argv[i], "-fmalloc-dce=2") == 0) {
            opt_set_malloc_dce(2);
        } else if (strcmp(argv[i], "-fmalloc-dce=1") == 0) {
            opt_set_malloc_dce(1);
        } else if (strcmp(argv[i], "-fmalloc-dce=0") == 0 ||
                   strcmp(argv[i], "-fno-malloc-dce") == 0) {
            opt_set_malloc_dce(0);
        } else if (strcmp(argv[i], "-fallocation-dce") == 0) {
            opt_set_allocation_dce(1);
        } else if (strcmp(argv[i], "-fno-allocation-dce") == 0) {
            opt_set_allocation_dce(0);
        } else if (strcmp(argv[i], "-flifetime-dse") == 0 ||
                   strcmp(argv[i], "-flifetime-dse=2") == 0) {
            opt_set_lifetime_dse(2);
        } else if (strcmp(argv[i], "-flifetime-dse=1") == 0) {
            opt_set_lifetime_dse(1);
        } else if (strcmp(argv[i], "-flifetime-dse=0") == 0 ||
                   strcmp(argv[i], "-fno-lifetime-dse") == 0) {
            opt_set_lifetime_dse(0);
        } else if (strcmp(argv[i], "-fstrict-aliasing") == 0) {
            opt_set_strict_aliasing(1);
        } else if (strcmp(argv[i], "-fno-strict-aliasing") == 0) {
            opt_set_strict_aliasing(0);
        } else if (strcmp(argv[i], "-fipa-strict-aliasing") == 0) {
            opt_set_ipa_strict_aliasing(1);
        } else if (strcmp(argv[i], "-fno-ipa-strict-aliasing") == 0) {
            opt_set_ipa_strict_aliasing(0);
        } else if (strcmp(argv[i], "-fipa-stack-alignment") == 0) {
            opt_set_ipa_stack_alignment(1);
        } else if (strcmp(argv[i], "-fno-ipa-stack-alignment") == 0) {
            opt_set_ipa_stack_alignment(0);
        } else if (strcmp(argv[i], "-finline-atomics") == 0) {
            opt_set_inline_atomics(1);
        } else if (strcmp(argv[i], "-fno-inline-atomics") == 0) {
            opt_set_inline_atomics(0);
        } else if (strcmp(argv[i], "-ffunction-cse") == 0) {
            opt_set_function_cse(1);
        } else if (strcmp(argv[i], "-fno-function-cse") == 0) {
            opt_set_function_cse(0);
        } else if (strcmp(argv[i], "-fgcse-lm") == 0) {
            opt_set_gcse_lm(1);
        } else if (strcmp(argv[i], "-fno-gcse-lm") == 0) {
            opt_set_gcse_lm(0);
        } else if (strcmp(argv[i], "-freorder-blocks") == 0) {
            opt_set_reorder_blocks(1);
        } else if (strcmp(argv[i], "-fno-reorder-blocks") == 0) {
            opt_set_reorder_blocks(0);
        } else if (strcmp(argv[i], "-ftoplevel-reorder") == 0) {
            opt_set_toplevel_reorder(1);
        } else if (strcmp(argv[i], "-fno-toplevel-reorder") == 0) {
            opt_set_toplevel_reorder(0);
        } else if (strcmp(argv[i], "-fdefer-pop") == 0) {
            opt_set_defer_pop(1);
        } else if (strcmp(argv[i], "-fno-defer-pop") == 0) {
            opt_set_defer_pop(0);
        } else if (strcmp(argv[i], "-fsplit-ivs-in-unroller") == 0) {
            opt_set_split_ivs_in_unroller(1);
        } else if (strcmp(argv[i], "-fno-split-ivs-in-unroller") == 0) {
            opt_set_split_ivs_in_unroller(0);
        } else if (strcmp(argv[i], "-fschedule-fusion") == 0) {
            opt_set_schedule_fusion(1);
        } else if (strcmp(argv[i], "-fno-schedule-fusion") == 0) {
            opt_set_schedule_fusion(0);
        } else if (opt_parse_pass_flag(argv[i])) {
            /* Table-driven GCC -O1 pass toggle (-f<pass> / -fno-<pass>). */
        } else if (strcmp(argv[i], "-fmath-errno") == 0) {
            opt_set_math_errno(1);
        } else if (strcmp(argv[i], "-fno-math-errno") == 0) {
            opt_set_math_errno(0);
        } else if (strcmp(argv[i], "-ffreestanding") == 0) {
            opt_set_freestanding(1);
        } else if (strcmp(argv[i], "-fhosted") == 0) {
            opt_set_freestanding(0);
        } else if (strcmp(argv[i], "-fbuiltin") == 0) {
            g_no_builtin = 0;
        } else if (strcmp(argv[i], "-fno-builtin") == 0) {
            g_no_builtin = 1;
        } else if (strncmp(argv[i], "-fno-builtin-", 13) == 0) {
            ir_disable_builtin(argv[i] + 13);
        } else if (strcmp(argv[i], "-fsanitize=address") == 0) {
            g_sanitize_address = 1;
        } else if (strncmp(argv[i], "-fsanitize=", 11) == 0) {
            /* Accept standard sanitize flags */
            if (strstr(argv[i], "address")) g_sanitize_address = 1;
        } else if (strcmp(argv[i], "-g") == 0) {
            want_debug = 1;
        } else if (strcmp(argv[i], "-pthread") == 0 ||
                   strcmp(argv[i], "-pthreads") == 0) {
            /* Accepted and ignored: nothing to do on a host where threads are
             * part of libc (Darwin keeps them in libSystem).  Taking it as an
             * error only pushed callers to spell the flag differently. */
        } else if (strcmp(argv[i], "-mno-avx") == 0) {
            g_no_avx = 1;
            g_avx512f = 0;
        } else if (strcmp(argv[i], "-mavx") == 0) {
            g_no_avx = 0;
            x86_vec_enable = 1;
        } else if (strcmp(argv[i], "-mno-avx512f") == 0) {
            g_avx512f = 0;
        } else if (strcmp(argv[i], "-mavx512f") == 0) {
            g_avx512f = 1;
            g_no_avx = 0;
            x86_vec_enable = 1;
        } else if (strcmp(argv[i], "--target") == 0 ||
                   strcmp(argv[i], "-target") == 0) {
            if (i + 1 >= argc) usage();
            target_arg = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target_arg = argv[i] + 9;
        } else if (strncmp(argv[i], "-target=", 8) == 0) {
            target_arg = argv[i] + 8;
        } else if (strncmp(argv[i], "-mcmodel=", 9) == 0) {
            const char *cm = argv[i] + 9;
            if (strcmp(cm, "small") == 0 || strcmp(cm, "medany") == 0) {
                codegen_set_code_model(0);
            } else if (strcmp(cm, "kernel") == 0) {
                codegen_set_code_model(1);
            } else {
                fprintf(stderr, "fakecc: unsupported -mcmodel=%s (use small or kernel)\n", cm);
                return 1;
            }
        } else if (strncmp(argv[i], "--image-base=", 13) == 0) {
            const char *s = argv[i] + 13;
            char *end = NULL;
            unsigned long long v = strtoull(s, &end, 0);
            if (!s[0] || (end && *end) || v == 0) {
                fprintf(stderr, "fakecc: bad --image-base=%s\n", s);
                return 1;
            }
            link_set_image_base((uint64_t)v);
        } else if (strcmp(argv[i], "--kernel-multiboot") == 0) {
            kernel_multiboot = 1;
            nostdlib = 1;
        } else if (strcmp(argv[i], "-T") == 0 || strcmp(argv[i], "--script") == 0) {
            if (i + 1 >= argc) usage();
            ld_script = argv[++i];
        } else if (strncmp(argv[i], "--script=", 9) == 0) {
            ld_script = argv[i] + 9;
            if (!ld_script[0]) {
                fprintf(stderr, "fakecc: empty --script=\n");
                return 1;
            }
        } else if (argv[i][0] == '-' && argv[i][1] == 'T' && argv[i][2] != '\0') {
            /* GNU ld style -Tpath */
            ld_script = argv[i] + 2;
        } else if (strcmp(argv[i], "-O0") == 0) {
            opt_level = 0;
        } else if (strcmp(argv[i], "-O2") == 0) {
            opt_level = 2;
        } else if (strcmp(argv[i], "-O3") == 0) {
            /* -O3 currently shares the -O2 opt pipeline (g_opt_o2_mode is
             * opt_level >= 2).  Kept as a distinct level so later passes can
             * grow beyond -O2 without changing the flag again. */
            opt_level = 3;
        } else if (argv[i][0] == '-' && argv[i][1] == 'O' && argv[i][2] != '\0') {
            /* -O1/-Os/-Ofast use the baseline optimization pipeline. */
            opt_level = 1;
        } else if (strcmp(argv[i], "-nostdlib") == 0) {
            nostdlib = 1;
        } else if (strcmp(argv[i], "-o") == 0) {
            if (i + 1 >= argc) usage();
            output_path = argv[++i];
        } else if (strcmp(argv[i], "-L") == 0) {
            if (i + 1 >= argc) usage();
            paths_add(&lib_paths, &num_lib_paths, argv[++i]);
        } else if (argv[i][0] == '-' && argv[i][1] == 'L') {
            paths_add(&lib_paths, &num_lib_paths, argv[i] + 2);
        } else if (strcmp(argv[i], "-l") == 0) {
            if (i + 1 >= argc) usage();
            needed = realloc(needed, ((size_t)num_needed + 1) * sizeof(char *));
            {
                const char *arg = argv[++i];
                needed[num_needed++] = (target->objfmt == TARGET_OBJFMT_PE)
                    ? pe_needed_from_l(arg)
                    : soname_from_l(arg, is_macho);
            }
        } else if (argv[i][0] == '-' && argv[i][1] == 'l') {
            needed = realloc(needed, ((size_t)num_needed + 1) * sizeof(char *));
            {
                const char *arg = argv[i] + 2;
                needed[num_needed++] = (target->objfmt == TARGET_OBJFMT_PE)
                    ? pe_needed_from_l(arg)
                    : soname_from_l(arg, is_macho);
            }
        } else if (is_pe_lib_input(argv[i])) {
            needed = realloc(needed, ((size_t)num_needed + 1) * sizeof(char *));
            needed[num_needed++] = xstrdup(argv[i]);
        } else if (ends_with(argv[i], ".so") || ends_with(argv[i], ".dylib")) {
            /* Pass a .so/.dylib path: DT_NEEDED/LC_LOAD_DYLIB = basename;
             * its dir joins -L/RUNPATH/LC_RPATH. */
            needed = realloc(needed, ((size_t)num_needed + 1) * sizeof(char *));
            needed[num_needed++] = soname_from_so_path(argv[i]);
            {
                char *d = dir_of(argv[i]);
                paths_add(&lib_paths, &num_lib_paths, d);
                free(d);
            }
        } else if (strncmp(argv[i], "-Wl,", 4) == 0) {
            /* Pass linker options through: -Wl,-rpath,/path etc. */
            const char *opt = argv[i] + 4;
            /* Parse comma-separated linker options. */
            while (*opt) {
                if (strncmp(opt, "-rpath,", 7) == 0) {
                    opt += 7;
                    /* rpath value runs until next comma or end. */
                    const char *end = strchr(opt, ',');
                    size_t len = end ? (size_t)(end - opt) : strlen(opt);
                    char *rpath = malloc(len + 1);
                    if (!rpath) { fprintf(stderr, "fakecc: out of memory\n"); exit(1); }
                    memcpy(rpath, opt, len);
                    rpath[len] = '\0';
                    /* On Mach-O an rpath is its own load command: dyld reads
                     * the list from the image and substitutes each entry for
                     * the @rpath prefix in a dylib's install name.  It is
                     * still added to the link-time search dirs, which is what
                     * the ELF side wants for DT_RUNPATH and lets a later -l
                     * resolve out of the same directory. */
                    paths_add(&lib_paths, &num_lib_paths, rpath);
                    emit_aux_rpath_add(rpath);
                    free(rpath);
                    opt += len;
                    if (*opt == ',') opt++;
                } else {
                    const char *end = strchr(opt, ',');
                    size_t len = end ? (size_t)(end - opt) : strlen(opt);
                    if ((len == 16 && strncmp(opt, "--export-dynamic", 16) == 0)
                        || (len == 15 && strncmp(opt, "-export-dynamic", 15) == 0)
                        || (len == 2 && strncmp(opt, "-E", 2) == 0)) {
                        export_dynamic = 1;
                    }
                    /* Skip unknown linker options silently (gcc-like). */
                    if (end) opt = end + 1;
                    else break;
                }
            }
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "fakecc: unknown option '%s'\n", argv[i]);
            usage();
        } else {
            inputs = realloc(inputs, (ninputs + 1) * sizeof(char *));
            inputs[ninputs++] = argv[i];
        }
    }

    if (ninputs == 0 || output_path == NULL) usage();

    if (ld_script) {
        LdScriptInfo ldi;
        if (ldscript_parse_file(ld_script, &ldi) != 0)
            return 1;
        int from_script_kmb = 0;
        if (ldscript_configure_link(&ldi, &from_script_kmb) != 0)
            return 1;
        if (from_script_kmb) {
            kernel_multiboot = 1;
            nostdlib = 1;
        }
    }

    for (int i = 0; i < ninputs; i++) {
        if (ends_with(inputs[i], ".cp")) {
            fprintf(stderr,
                    "fakecc: unsupported source file '%s'\n",
                    inputs[i]);
            exit(1);
        }
    }

    /* x86-only vector-width switches: arm64 always passes 16-byte NEON
     * vectors; -mavx/-mavx512f are meaningless there.  The -mno-* forms
     * are accepted as no-ops (gcc-like). */
    if (target->arch == TARGET_ARCH_ARM64 && x86_vec_enable) {
        fprintf(stderr,
                "fakecc: -mavx/-mavx512f apply only to the x86-64 target; "
                "arm64 always uses 16-byte NEON vectors\n");
        exit(1);
    }

    /* Fail early while the arm64/Mach-O backend is being built out, rather
     * than emitting an ELF file under the wrong assumption. */
    if (!target_backend_ready(target)) {
        fprintf(stderr,
                "fakecc: target '%s' is not supported by this build yet\n",
                target->triple);
        exit(1);
    }

    PkgContext pkg;
    pkg_ctx_init(&pkg);
    add_pkg_env_paths(&pkg);
    /* Go-style remote imports: module cache, offline switch, fakecc.mod. */
    const char *cache_env = getenv("FAKECC_MODCACHE");
    if (cache_env && cache_env[0]) pkg_ctx_set_cache_dir(&pkg, cache_env);
    if (cli_cache) pkg_ctx_set_cache_dir(&pkg, cli_cache);
    if (cli_offline || getenv("FAKECC_PKG_OFFLINE"))
        pkg_ctx_set_offline(&pkg, 1);
    if (cli_mod && strcmp(cli_mod, "readonly") == 0)
        pkg.mod_readonly = 1;
    char *modfile = cli_modfile ? xstrdup(cli_modfile) : find_modfile_upwards();
    if (modfile) {
        if (pkg_ctx_load_modfile(&pkg, modfile) != 0) {
            fprintf(stderr, "fakecc: warning: cannot read '%s'\n", modfile);
        } else {
            /* fakecc.sum lives next to the module file, like go.sum. */
            char *mdir = dir_of(modfile);
            size_t sn = strlen(mdir) + 16;
            char *sum = xmalloc(sn);
            snprintf(sum, sn, "%s/fakecc.sum", mdir);
            free(mdir);
            pkg.sum_path = sum;
        }
        free(modfile);
    }

    char *rt_dir = find_rt_dir(argv[0]);
    /* import runtime looks up a directory named runtime next to each search path. */
    if (rt_dir) {
        char *parent = dir_of(rt_dir);
        pkg_ctx_add_path(&pkg, parent);
        free(parent);
    }
    /* Also search next to each input so user packages resolve. */
    for (int i = 0; i < ninputs; i++) {
        if (is_obj_input(inputs[i])) continue;
        char *d = dir_of(inputs[i]);
        pkg_ctx_add_path(&pkg, d);
        free(d);
    }

    /* Resolve the module graph before parsing anything: minimal version
     * selection needs the whole graph, and a version chosen after a package
     * was already compiled could not be applied. */
    {
        const char **files = malloc((size_t)(ninputs + 1) * sizeof(char *));
        int nfiles = 0;
        for (int i = 0; i < ninputs; i++) {
            if (is_obj_input(inputs[i]) || is_asm_input(inputs[i])) continue;
            files[nfiles++] = inputs[i];
        }
        if (pkg_ctx_resolve_modules(&pkg, files, nfiles) != FAKECC_OK) {
            free(files);
            exit(1);
        }
        free(files);
    }

    /* Local-Exec TPOFF32 only for final ELF executables.  Relocatable
     * objects (-c) may later link into a DSO, and ld.so rejects dynamic
     * TPOFF32 in shared objects (-shared).  Unit tests / library snippets
     * keep the default (IE) unless fakecc_compile_files opts into LE. */
    if (!compile_only && !is_shared
        && target_current()->objfmt == TARGET_OBJFMT_ELF)
        g_tls_local_exec = 1;
    else
        g_tls_local_exec = 0;

    /* NASM-syntax .asm: -f bin (flat) or -f elf64 / -c (ET_REL). */
    if (ninputs == 1 && is_nasm_input(inputs[0]) &&
        (nasm_fmt == 0 || nasm_fmt == 1 || compile_only)) {
        if (!output_path) {
            fprintf(stderr, "fakecc: -o is required for .asm assembly\n");
            exit(1);
        }
        NasmFormat fmt = (nasm_fmt == 0) ? NASM_FMT_BIN : NASM_FMT_ELF64;
        if (nasm_fmt < 0) fmt = NASM_FMT_ELF64; /* -c .asm defaults to elf64 */
        char *src = read_file(inputs[0]);
        if (assemble_nasm(src, inputs[0], fmt, output_path) != 0) {
            free(src);
            exit(1);
        }
        free(src);
        free(inputs);
        free(rt_dir);
        pkg_ctx_free(&pkg);
        return 0;
    }

    if (compile_only) {
        if (ninputs != 1) {
            fprintf(stderr, "fakecc: -c requires exactly one input\n");
            exit(1);
        }
        if (num_needed > 0 || num_lib_paths > 0 || nodefaultlibs || nostdlib) {
            fprintf(stderr,
                    "fakecc: -l / -L / -nostdlib / -nodefaultlibs are link-time options\n");
            exit(1);
        }
        EmitModule em;
        emit_module_init(&em);
        emit_set_object_mode(1);
        if (is_asm_input(inputs[0])) {
            if (target->arch != TARGET_ARCH_X86_64) {
                fprintf(stderr, "fakecc: .S assembly requires x86_64 target\n");
                exit(1);
            }
            char *src = read_file(inputs[0]);
            if (assemble_s_file(src, inputs[0], &em) != 0) {
                free(src);
                exit(1);
            }
            free(src);
        } else {
            TranslationUnit tu;
            char *src = read_file(inputs[0]);
            if (parse_source(src, inputs[0], &tu, &pkg) != FAKECC_OK) {
                free(src);
                exit(1);
            }
            free(src);
            int low = lower_tu(&tu, inputs[0], &em, opt_level, want_debug, &pkg);
            if (low != FAKECC_OK) {
                tu_free(&tu);
                exit(1);
            }
            tu_free(&tu);
        }
        emit_set_object_mode(0);
        emit_obj(&em, output_path);
        module_free(&em);
        free(inputs);
        free(rt_dir);
        pkg_ctx_free(&pkg);
        return 0;
    }

    if (is_shared && !nostdlib) {
        /* Unless the user explicitly requested standard library or packages,
         * a shared library is freestanding and does not auto-link runtime/ */
        nostdlib = 1;
    }

    if (target->objfmt != TARGET_OBJFMT_PE)
        require_libs_found(needed, num_needed, lib_paths, num_lib_paths);
    register_aux_dylibs(needed, num_needed, lib_paths, num_lib_paths);

    int nrt = 0;
    if (!nostdlib) {
        if (!rt_dir) {
            fprintf(stderr,
                    "fakecc: cannot find runtime/ (set FAKECC_RT or run from the source tree)\n");
            exit(1);
        }
        nrt = 1;
    }

    /* Preload builtin rt so its TUs are parsed once and cached. */
    SourceLoc zloc = {0};
    if (nrt)
        pkg_load(&pkg, rt_pkg_name(), zloc);

    TranslationUnit *user_tus = malloc((size_t)ninputs * sizeof(TranslationUnit));
    if (!user_tus) {
        fprintf(stderr, "fakecc: out of memory\n");
        exit(1);
    }

    /* Phase 1: parse user sources, then fold each TU into its package so the
     * next file's parse can see sibling typedefs/structs.  Same-package types
     * are visible via is_type_start -> pkg_find_struct/typedef regardless of
     * parse order. */
    TokenArray *user_tokens = malloc((size_t)ninputs * sizeof(TokenArray));
    if (!user_tokens) {
        fprintf(stderr, "fakecc: out of memory\n");
        exit(1);
    }
    for (int i = 0; i < ninputs; i++) {
        tu_init(&user_tus[i]);
        if (is_obj_input(inputs[i]) || is_asm_input(inputs[i])) {
            token_array_init(&user_tokens[i]);
        } else {
            char *src = read_file(inputs[i]);
            token_array_init(&user_tokens[i]);
            if (lex(src, inputs[i], &user_tokens[i]) != FAKECC_OK) {
                free(src);
                exit(1);
            }
            free(src);
        }
    }

    for (int i = 0; i < ninputs; i++) {
        if (is_obj_input(inputs[i])) {
            /* .o/.obj inputs have no TU; mark package.name NULL as a sentinel. */
            memset(&user_tus[i], 0, sizeof(user_tus[i]));
        } else {
            if (parse_in_pkg(&user_tokens[i], &user_tus[i], &pkg) != FAKECC_OK)
                exit(1);
            if (user_tus[i].package.name) {
                TranslationUnit *one = &user_tus[i];
                pkg_register_tus(&pkg, user_tus[i].package.name, &one, 1);
            }
        }
        token_array_free(&user_tokens[i]);
    }
    free(user_tokens);

    /* Count package files to link: every loaded package except the user's own.
     * A package is "the user's own" when owns_files == 0 — its TUs were the CLI
     * inputs, already folded into the package as shallow copies that we dropped
     * after build_exports (pkg_register_tus), and codegen'd in Phase 2.  The
     * builtin rt plus any package pulled in by `import` (transitively, since
     * pkg_load resolves imports recursively) have owns_files == 1 and must be
     * codegen'd here. */
    int nlinked_files = 0;
    for (size_t p = 0; p < pkg.npkgs; p++) {
        Package *pp = pkg.pkgs[p];
        if (!pp->owns_files) continue;
        nlinked_files += (int)pp->nfiles;
    }
    /* The Darwin runtime is linked by default.  It has to be: without it a
     * program has no printf, no malloc, no string functions, and e2e -O1
     * scores 2474 against 2536 with it (see docs/t16-darwin-runtime-port.md
     * for how that gap closed).  FAKECC_ARM64_RUNTIME=0 still links
     * freestanding user code, which is the older behaviour and useful when
     * bisecting a runtime problem.  Both gates below read this one value --
     * when they were separate expressions they drifted, and the second one
     * filling modules the first had not reserved produced a segfault rather
     * than anything resembling the real fault. */
    const char *arm64_rt = getenv("FAKECC_ARM64_RUNTIME");
    int arm64_link_runtime = !arm64_rt || strcmp(arm64_rt, "0") != 0;
    if (target_current()->arch == TARGET_ARCH_ARM64
        && !arm64_link_runtime)
        nlinked_files = 0;

    /* -shared means something different on Mach-O, and this backend cannot
     * build it: a dylib is MH_DYLIB with an LC_ID_DYLIB and no entry stub,
     * its exports reach dyld through an LC_DYLD_INFO export trie, and --
     * the part that decides whether it is worth building at all -- nothing
     * could consume the result: the Mach-O link path has no -l, and the
     * runtime exposes no dlopen.  Refused here, before any compilation,
     * because otherwise the message the user sees is "no 'main' function
     * found", which sends them looking for a main function that was never
     * the problem. */
    if (is_shared && target_current()->objfmt == TARGET_OBJFMT_MACHO
        && !compile_only) {
        fprintf(stderr,
                "fakecc: -shared is not implemented for the arm64-macos "
                "target: it needs an MH_DYLIB with LC_ID_DYLIB and an export "
                "trie, and there is no -l or dlopen here to consume it\n");
        exit(1);
    }

    int nmods = ninputs + nlinked_files;
    /* A TU that defines no main is legal as soon as more than one module
     * contributes to the link -- the arm64 backend emits its entry stub in
     * whichever TU owns main, so it must not reject the others.  Count only
     * real source TUs: a prebuilt .o input never carries one. */
    int nsource_tus = 0;
    for (int i = 0; i < ninputs; i++) {
        if (is_obj_input(inputs[i]))
            continue;
        nsource_tus++;
    }
    int multi_tu = nsource_tus + nlinked_files > 1;
    emit_set_multi_tu(multi_tu);
    /* runtime/malloc.c is linked together with these TUs, so it owns
     * malloc/free/calloc/realloc.  FAKECC_ARM64_RUNTIME=0 drops the runtime
     * files from the link even when !nostdlib (arm64_freestanding above), and
     * then the inline fallback is all there is. */
    int runtime_alloc = nrt
                        && !(target_current()->arch == TARGET_ARCH_ARM64
                             && !arm64_link_runtime);
    emit_set_runtime_alloc(runtime_alloc);

    EmitModule *mods = malloc((size_t)nmods * sizeof(EmitModule));
    EmitModule **mod_ptrs = malloc((size_t)nmods * sizeof(EmitModule *));
    if (!mods || !mod_ptrs) {
        fprintf(stderr, "fakecc: out of memory\n");
        exit(1);
    }

    /* Phase 2: sema + codegen user modules. */
    for (int i = 0; i < ninputs; i++) {
        if (is_obj_input(inputs[i])) {
            if (emit_obj_read(inputs[i], &mods[i]) != 0) exit(1);
        } else if (is_asm_input(inputs[i])) {
            emit_module_init(&mods[i]);
            char *src = read_file(inputs[i]);
            if (assemble_s_file(src, inputs[i], &mods[i]) != 0) {
                free(src);
                exit(1);
            }
            free(src);
            tu_free(&user_tus[i]);
        } else {
            if (lower_tu(&user_tus[i], inputs[i], &mods[i], opt_level, want_debug, &pkg) != FAKECC_OK)
                exit(1);
            tu_free(&user_tus[i]);
        }
        mod_ptrs[i] = &mods[i];
        /* A definition here outranks the same name from a package, so a
         * program can replace memcpy or fputs with its own. */
        mods[i].is_user_tu = 1;
    }
    free(user_tus);

    /* Must agree exactly with the nlinked_files reservation above.  The two
     * used to differ (that one was unconditional, this one carried
     * !nostdlib), so arm64 + -nostdlib let Phase 3 fill modules into an array
     * that was never sized for them and the tail reached emit_link
     * uninitialized. */
    int arm64_freestanding =
        target_current()->arch == TARGET_ARCH_ARM64
        && !nostdlib
        && !arm64_link_runtime;

    /* Resolve the runtime cache directory.  Only the builtin runtime is ever
     * cached, and only when it is the sole package contributing files: an
     * object-mode runtime module linked next to a whole-program package
     * module is a combination nothing else produces. */
    char *rt_cache_dir = NULL;
    /* The runtime cache stores relocatable objects (ELF, Mach-O, or COFF). */
    if (nrt && !arm64_freestanding) {
        int npkg_files = 0;
        for (size_t p = 0; p < pkg.npkgs; p++)
            if (pkg.pkgs[p]->owns_files) npkg_files++;
        if (npkg_files == 1) {
            char key[17];
            char *base = rt_cache_base();
            int ok = base
                     && rt_cache_key(argc, argv, rt_dir, opt_level, want_debug,
                                     multi_tu, runtime_alloc, arm64_link_runtime,
                                     key);
            if (getenv("FAKECC_RTCACHE_DEBUG")) {
                fprintf(stderr, "[rtcache] base=%s npkg_files=%d ok=%d key=%s "
                        "opt=%d dbg=%d multi=%d alloc=%d arm64rt=%d\n",
                        base ? base : "(null)", npkg_files, ok,
                        ok ? key : "-", opt_level, want_debug, multi_tu,
                        runtime_alloc, arm64_link_runtime);
                for (int ai = 0; ai < argc; ai++)
                    fprintf(stderr, "[rtcache] argv[%d]=%s\n", ai, argv[ai]);
            }
            if (base && ok) {
                char *sub = malloc(strlen(base) + 24);
                if (sub) {
                    snprintf(sub, strlen(base) + 24, "%s/rt-%s", base, key);
                    if (rt_mkdir_p(sub)) rt_cache_dir = sub;
                    else free(sub);
                }
            }
            free(base);
        }
    }

    /* Phase 3: codegen already-parsed package files (builtin rt + any package
     * pulled in by `import`).  The user's own package is skipped: it has
     * owns_files == 0 (its TUs were the CLI inputs, codegen'd in Phase 2). */
    int mi = ninputs;
    for (size_t p = 0; p < pkg.npkgs; p++) {
        Package *pp = pkg.pkgs[p];
        if (!pp->owns_files) continue;
        int is_rt = rt_cache_dir != NULL
                 && strcmp(pp->name, rt_pkg_name()) == 0;
        for (size_t f = 0; f < pp->nfiles; f++) {
            if (arm64_freestanding) break;     /* runtime ported in T16+ */
            char objname[32];
            snprintf(objname, sizeof objname, "%u.o", (unsigned)f);
            if (is_rt) {
                char *cached = path_join(rt_cache_dir, objname);
                /* Probe first: emit_obj_read reports a missing file on
                 * stderr, and a cold cache misses 14 times per invocation. */
                if (file_readable(cached) && emit_obj_read(cached, &mods[mi]) == 0) {
                    free(cached);
                    mod_ptrs[mi] = &mods[mi];
                    mi++;
                    continue;
                }
                free(cached);
            }
            char *fake = path_join(pp->dir, "_.c");
            /* Object mode only for the cached module: a .o has to carry its
             * own relocations, and this is exactly what a `-c` input looks
             * like to the rest of the link. */
            if (is_rt) emit_set_object_mode(1);
            /* User -O0 stays -O0.  The builtin runtime is the same code a
             * default -O1 link already compiles; an -O0 memcpy/malloc/strcmp
             * is what makes a fakecc -O0 compiler lose the self-host gate
             * to the gcc -O0 compiler, which links libc. */
            int file_opt = opt_level;
            if (strcmp(pp->name, rt_pkg_name()) == 0 && file_opt < 1)
                file_opt = 1;
            if (lower_tu(&pp->files[f], fake, &mods[mi], file_opt, want_debug, &pkg) != FAKECC_OK)
                exit(1);
            if (is_rt) {
                emit_set_object_mode(0);
                /* Publish with rename(2): a test suite fans cases out with
                 * xargs -P, so several compilers race on the same file, and
                 * a half-written .o read back by one of them would be a
                 * miscompile that looks like a codegen bug.  rename is the
                 * only step here that another process cannot observe
                 * half-done.  A failed publish just means the next run
                 * rebuilds this module. */
                char *cached = path_join(rt_cache_dir, objname);
                /* tmpnam is pid+sequence, so two compilers racing on the
                 * same module write different scratch names; only the
                 * basename is used, which keeps the scratch file in the
                 * cache directory so the rename below cannot cross a
                 * filesystem. */
#if !defined(FAKECC_SELFHOST)
                char tname[64];
                snprintf(tname, sizeof tname, ".tmp-%lu-%u.o",
                         rt_getpid(), (unsigned)f);
                const char *tbase = tname;
#else
                const char *tn = tmpnam(NULL);
                const char *slash = NULL;
                if (tn) {
                    for (const char *q = tn; *q; q++)
                        if (*q == '/' || *q == '\\') slash = q;
                }
                const char *tbase = slash ? slash + 1 : (tn ? tn : "tmp");
#endif
                size_t tlen = strlen(rt_cache_dir) + strlen(tbase) + 2;
                char *tmp = malloc(tlen);
                if (tmp) {
                    snprintf(tmp, tlen, "%s/%s", rt_cache_dir, tbase);
                    emit_obj(&mods[mi], tmp);
#if defined(_WIN32)
                    if (file_readable(cached)) {
                        remove(tmp);
                    } else if (rename(tmp, cached) != 0) {
                        remove(tmp);
                    }
#else
                    if (rename(tmp, cached) != 0) remove(tmp);
#endif
                    free(tmp);
                }
                free(cached);
            }
            free(fake);
            mod_ptrs[mi] = &mods[mi];
            mi++;
        }
    }
    free(rt_cache_dir);

    if (kernel_multiboot) {
        /* S1+S2: write relocatable temps (or reuse .o inputs) and run the
         * dual-segment Multiboot ELF32 linker (boot/linker.ld / ldfake). */
        if (is_shared) {
            fprintf(stderr, "fakecc: --kernel-multiboot incompatible with -shared\n");
            exit(1);
        }
        char **kpaths = calloc((size_t)nmods, sizeof(char *));
        char **temps = calloc((size_t)nmods, sizeof(char *));
        if (!kpaths || !temps) {
            fprintf(stderr, "fakecc: out of memory\n");
            exit(1);
        }
        int nk = 0;
        for (int i = 0; i < nmods; i++) {
            if (i < ninputs && is_obj_input(inputs[i])) {
                kpaths[nk++] = (char *)inputs[i];
                continue;
            }
{
                /* tmpnam (stdio) avoids <unistd.h>/getpid so bootstrap
                 * preprocess (-nostdinc + v0/fakeinc) still works. */
                const char *tn = tmpnam(NULL);
                if (!tn) {
                    fprintf(stderr, "fakecc: tmpnam failed\n");
                    exit(1);
                }
                char buf[256];
                snprintf(buf, sizeof buf, "%s.o", tn);
                temps[i] = xstrdup(buf);
                if (!temps[i]) exit(1);
            }
            emit_set_object_mode(1);
            emit_obj(mod_ptrs[i], temps[i]);
            emit_set_object_mode(0);
            kpaths[nk++] = temps[i];
        }
        if (link_kernel_multiboot((const char **)kpaths, (size_t)nk, output_path) != 0)
            exit(1);
        for (int i = 0; i < nmods; i++) {
            if (temps[i]) {
                remove(temps[i]);
                free(temps[i]);
            }
        }
        free(temps);
        free(kpaths);
    } else {
        link_set_export_dynamic(export_dynamic);
        emit_link(mod_ptrs, (size_t)nmods, output_path,
                  (const char **)needed, (size_t)num_needed,
                  nodefaultlibs || nostdlib,
                  (const char **)lib_paths, (size_t)num_lib_paths, want_debug,
                  is_shared);
    }

    for (int i = 0; i < nmods; i++) module_free(&mods[i]);
    free(mod_ptrs);
    free(mods);
    free(inputs);
    free(rt_dir);
    for (int i = 0; i < num_needed; i++) free(needed[i]);
    free(needed);
    for (int i = 0; i < num_lib_paths; i++) free(lib_paths[i]);
    free(lib_paths);
    /* The dylib table outlives every link that could consult it, so nothing
     * inside the compiler releases it.  Freed here because the ASan build
     * treats a reachable allocation at exit exactly like a lost one. */
    emit_aux_reset();
    pkg_ctx_free(&pkg);
    return 0;
}
