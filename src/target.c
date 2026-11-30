#include "fakecc/target.h"

#include <stdlib.h>
#include <string.h>

/* This module is the one sanctioned place for host-platform detection:
 * host_default() answers only "which target is the host default", it
 * never leaks into the neutral compiler layers. */

static const TargetDesc TARGET_X86_64_LINUX = {
    TARGET_ARCH_X86_64,
    TOS_LINUX,
    TARGET_OBJFMT_ELF,
    64,
    32,                    /* YMM: 32-byte vectors by default (-mavx) */
    "x86_64-linux",
    6,
    1,
};

static const TargetDesc TARGET_ARM64_MACOS = {
    TARGET_ARCH_ARM64,
    TOS_MACOS,
    TARGET_OBJFMT_MACHO,
    64,
    16,                    /* NEON Q registers are 16 bytes */
    "arm64-macos",
    8,
    0,
};

/* Microsoft x64 calling convention: 4 argument registers (RCX, RDX, R8, R9),
 * 32-byte shadow space, callee-saved RSI/RDI. */
static const TargetDesc TARGET_X86_64_WINDOWS = {
    TARGET_ARCH_X86_64,
    TOS_WINDOWS,
    TARGET_OBJFMT_PE,
    64,
    32,
    "x86_64-windows",
    4,
    1,
};

const TargetDesc *target_parse(const char *triple);

const TargetDesc *target_x86_64_linux(void)   { return &TARGET_X86_64_LINUX; }
const TargetDesc *target_arm64_macos(void)    { return &TARGET_ARM64_MACOS; }
const TargetDesc *target_x86_64_windows(void) { return &TARGET_X86_64_WINDOWS; }

static const TargetDesc *host_default(void) {
    /* fakeos N1 / bootstrap: allow forcing Linux ELF without patching sources.
     * Compile with -DFAKECC_BOOTSTRAP_LINUX, or set FAKECC_HOST_DEFAULT at run
     * time (also useful from /etc/fakecc.flags wrappers). */
#if defined(FAKECC_BOOTSTRAP_LINUX)
    return &TARGET_X86_64_LINUX;
#else
    {
        const char *env = getenv("FAKECC_HOST_DEFAULT");
        if (env && env[0]) {
            const TargetDesc *t = target_parse(env);
            if (t) return t;
        }
    }
    /* FAKECC_SELFHOST is defined while translate.py preprocesses the v0
     * sources, so the host #ifdefs below are stripped from the committed
     * snapshot and the self-host branch remains identical on every CI
     * machine. Native cmake builds of src/ do not define FAKECC_SELFHOST, so
     * they keep the #ifdefs. Bootstrap scripts export FAKECC_HOST_DEFAULT for
     * the self-host path. */
#if !defined(FAKECC_SELFHOST)
#if defined(_WIN32)
    return &TARGET_X86_64_WINDOWS;
#elif defined(__APPLE__) && defined(__aarch64__)
    return &TARGET_ARM64_MACOS;
#else
    return &TARGET_X86_64_LINUX;
#endif
#else
    {
        const char *os = getenv("OS");
        if (os && strcmp(os, "Windows_NT") == 0)
            return &TARGET_X86_64_WINDOWS;
    }
    return &TARGET_X86_64_LINUX;
#endif
#endif /* !FAKECC_BOOTSTRAP_LINUX */
}

static const TargetDesc *g_current = NULL;

const TargetDesc *target_current(void) {
    return g_current ? g_current : host_default();
}

void target_set_current(const TargetDesc *t) {
    g_current = t;
}

const TargetDesc *target_default(void) {
    return host_default();
}

/* Architecture token recognition; returns the arch enum or UNKNOWN. */
static TargetArch parse_arch(const char *tok, size_t len) {
    if ((len == 6 && strncmp(tok, "x86_64", 6) == 0) ||
        (len == 5 && strncmp(tok, "amd64", 5) == 0))
        return TARGET_ARCH_X86_64;
    if ((len == 5 && strncmp(tok, "arm64", 5) == 0) ||
        (len == 7 && strncmp(tok, "aarch64", 7) == 0))
        return TARGET_ARCH_ARM64;
    return TARGET_ARCH_UNKNOWN;
}

/* OS token recognition within a triple's remaining components. */
static TargetOS parse_os_token(const char *tok, size_t len) {
    if (len == 5 && strncmp(tok, "linux", 5) == 0)
        return TOS_LINUX;
    /* Version suffixes are common: "macos26", "darwin24.0.0". */
    if (len >= 5 && strncmp(tok, "macos", 5) == 0)
        return TOS_MACOS;
    if (len >= 6 && strncmp(tok, "darwin", 6) == 0)
        return TOS_MACOS;
    /* "windows", "windows-msvc" is split so the token is "windows".
     * "mingw32" / "mingw" and a bare "win32" / "msvc" component too. */
    if (len >= 7 && strncmp(tok, "windows", 7) == 0)
        return TOS_WINDOWS;
    if (len >= 5 && strncmp(tok, "mingw", 5) == 0)
        return TOS_WINDOWS;
    if (len == 5 && strncmp(tok, "win32", 5) == 0)
        return TOS_WINDOWS;
    if (len == 4 && strncmp(tok, "msvc", 4) == 0)
        return TOS_WINDOWS;
    return TOS_UNKNOWN;
}

const TargetDesc *target_parse(const char *triple) {
    if (!triple || !*triple) return NULL;

    TargetArch arch = TARGET_ARCH_UNKNOWN;
    TargetOS os = TOS_UNKNOWN;

    /* Split on '-' in place over the const string.  First component is the
     * architecture; scan the remaining components for an OS token (so both
     * "arm64-macos" and "aarch64-apple-darwin24" parse). */
    const char *p = triple;
    int first = 1;
    while (*p) {
        const char *dash = strchr(p, '-');
        size_t len = dash ? (size_t)(dash - p) : strlen(p);
        if (first) {
            arch = parse_arch(p, len);
            first = 0;
        } else if (os == TOS_UNKNOWN) {
            os = parse_os_token(p, len);
        }
        if (!dash) break;
        p = dash + 1;
    }

    /* x86_64-macos (Rosetta) and aarch64-linux are explicit non-goals.
     * arm64 Windows is not delivered. */
    if (arch == TARGET_ARCH_X86_64 && os == TOS_LINUX)
        return &TARGET_X86_64_LINUX;
    if (arch == TARGET_ARCH_ARM64 && os == TOS_MACOS)
        return &TARGET_ARM64_MACOS;
    if (arch == TARGET_ARCH_X86_64 && os == TOS_WINDOWS)
        return &TARGET_X86_64_WINDOWS;
    return NULL;
}

int target_backend_ready(const TargetDesc *t) {
    if (!t) return 0;
    /* The arm64 Mach-O backend can emit runnable freestanding executables
     * from T5; -c object support lands in T14.  (Used to gate the driver.) */
    return 1;
}
