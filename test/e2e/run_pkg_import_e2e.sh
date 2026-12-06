#!/usr/bin/env bash
# Go-style package imports: nested import paths, package-clause names,
# aliases, automatic remote fetching, the module cache, @ref versions,
# fakecc.mod (module/require/replace) and offline mode.
#
# The "remote" host is a local git repository wired up with git's insteadOf,
# so the suite exercises the real clone -> cache -> compile path without
# needing network access.
set -uo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
FAKECC=${1:-"$ROOT/build/fakecc"}
case "$FAKECC" in
    /*|[A-Za-z]:*) ;;
    *) FAKECC="$ROOT/$FAKECC" ;;
esac
if [ ! -x "$FAKECC" ] && [ -x "$FAKECC.exe" ]; then FAKECC="$FAKECC.exe"; fi
if [ ! -x "$FAKECC" ]; then echo "fakecc not found: $FAKECC" >&2; exit 1; fi
export FAKECC_RT="$ROOT/runtime"

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
cd "$ROOT" || exit 1
FAIL=0

pass() { echo "PASS $1"; }
fail() { echo "FAIL $1" >&2; FAIL=1; }

# Compile a source, run it, and compare its exit code with `$1`.
run_expect() {
    local want=$1 src=$2
    shift 2
    local exe="$TMP/$(basename "$src" .c).exe"
    if ! "$FAKECC" "$@" "$src" -o "$exe" >"$TMP/cc.log" 2>&1; then
        echo "FAIL compile: $src" >&2
        sed -n '1,20p' "$TMP/cc.log" >&2
        FAIL=1
        return
    fi
    "$exe"
    local got=$?
    if [ "$got" != "$want" ]; then
        echo "FAIL run: $src (want $want, got $got)" >&2
        FAIL=1
    else
        pass "$(basename "$src") -> $got"
    fi
}

# --- local, Go-style nested packages -----------------------------------
mkdir -p "$TMP/root/example.com/team/math" "$TMP/root/example.com/team/adddir"
# Environment variables are not path-converted by MSYS, unlike argv, so give
# the compiler a native path for the package search root.
TMP_WIN=$(cd "$TMP" && (pwd -W 2>/dev/null || pwd))
export FAKECC_PKG="$TMP_WIN/root"
cat >"$TMP/root/example.com/team/math/math.c" <<'EOF'
package math;
int add(int a, int b) { return a + b; }
EOF
cat >"$TMP/root/example.com/team/adddir/calc.c" <<'EOF'
package calc;
int twice(int x) { return x * 2; }
EOF
cat >"$TMP/local.c" <<'EOF'
package main;
import "example.com/team/math";
import "example.com/team/adddir";
int main(void) { return math.add(2, 3) + calc.twice(4); }
EOF
# 5 + 8 = 13.  `adddir` holds `package calc;` — Go lets the package clause,
# not the directory name, decide the qualifier.
run_expect 13 "$TMP/local.c" --offline

# --- a real (but network-free) remote fetch -----------------------------
mkdir -p "$TMP/fakerepo"
cat >"$TMP/fakerepo/hello.c" <<'EOF'
package hello;
int value(void) { return 7; }
EOF
git -C "$TMP/fakerepo" init -q
git -C "$TMP/fakerepo" add hello.c
git -C "$TMP/fakerepo" -c user.email=test@example.com -c user.name=test \
    commit -qm init
git -C "$TMP/fakerepo" tag v1.0

# Git accepts a local path as a remote, so the insteadOf target is a plain
# native path: file:// spellings differ between Git Bash, MSYS2 and POSIX.
if REPO_PATH=$(cd "$TMP/fakerepo" && pwd -W 2>/dev/null); then
    :
elif command -v cygpath >/dev/null 2>&1; then
    REPO_PATH=$(cd "$TMP/fakerepo" && cygpath -m "$(pwd)")
else
    REPO_PATH=$(cd "$TMP/fakerepo" && pwd)
fi
case "$REPO_PATH" in
    /[A-Za-z]:/*) REPO_PATH=${REPO_PATH#/} ;;
esac
export GIT_CONFIG_COUNT=1
export GIT_CONFIG_KEY_0="url.${REPO_PATH}.insteadOf"
export GIT_CONFIG_VALUE_0="https://fake.example.com/acme/hello"

CACHE="$TMP/cache"
cat >"$TMP/remote.c" <<'EOF'
package main;
import h "fake.example.com/acme/hello";
int main(void) { return h.value(); }
EOF
run_expect 7 "$TMP/remote.c" --pkg-cache="$CACHE"
[ -f "$CACHE/fake.example.com/acme/hello@HEAD/hello.c" ] \
    || fail "cache layout host/owner/repo@HEAD"
# Second compile must be a cache hit (no new clone needed).
run_expect 7 "$TMP/remote.c" --pkg-cache="$CACHE"

# --- @ref versions are cached separately --------------------------------
cat >"$TMP/tag.c" <<'EOF'
package main;
import "fake.example.com/acme/hello@v1.0";
int main(void) { return hello.value(); }
EOF
run_expect 7 "$TMP/tag.c" --pkg-cache="$CACHE"
[ -f "$CACHE/fake.example.com/acme/hello@v1.0.0/hello.c" ] \
    || fail "versioned cache key repo@v1.0.0 (v1.0 canonicalised)"

# --- offline mode refuses an uncached remote package --------------------
cat >"$TMP/offline.c" <<'EOF'
package main;
import "fake.example.com/acme/missing";
int main(void) { return 0; }
EOF
if "$FAKECC" --pkg-cache="$TMP/emptycache" --offline \
        "$TMP/offline.c" -o "$TMP/offline.exe" >"$TMP/off.log" 2>&1; then
    fail "offline mode fetched a package"
else
    pass "offline mode refuses an uncached remote package"
fi

# --- fakecc.mod: replace and require ------------------------------------
mkdir -p "$TMP/mod/localmath" "$TMP/modcache/github.com/acme/hello@v1.0.0"
cat >"$TMP/mod/localmath/math.c" <<'EOF'
package math;
int add(int a, int b) { return 99; }
EOF
cat >"$TMP/modcache/github.com/acme/hello@v1.0.0/hello.c" <<'EOF'
package hello;
int value(void) { return 7; }
EOF
cat >"$TMP/mod/fakecc.mod" <<'EOF'
module example.com/me/app
replace example.com/team/math => localmath
require github.com/acme/hello v1.0
EOF
cat >"$TMP/modmain.c" <<'EOF'
package main;
import "example.com/team/math";
import "github.com/acme/hello";
int main(void) { return math.add(1, 2) + hello.value(); }
EOF
# 99 + 7 = 106; the require pins the cached hello@v1.0.
run_expect 106 "$TMP/modmain.c" --modfile="$TMP/mod/fakecc.mod" \
    --pkg-cache="$TMP/modcache" --offline

# --- minimal version selection ----------------------------------------
# A requires C v1.2.0 and B requires C v1.5.0.  MVS keeps the maximum, so
# every import of C compiles against v1.5.0 and the program returns
# 1 + 2 + 15.  No conflict, no duplicate copy of the package.
MVSROOT="$TMP/mvsroot"
mkdir -p "$MVSROOT/example.com/a" "$MVSROOT/example.com/b" \
         "$MVSROOT/example.com/c@v1.2.0" "$MVSROOT/example.com/c@v1.5.0" \
         "$MVSROOT/example.com/c@v2.0.0"
printf 'package a;\nint av(void) { return 1; }\n' \
    >"$MVSROOT/example.com/a/a.c"
printf 'module example.com/a\nrequire example.com/c v1.2.0\n' \
    >"$MVSROOT/example.com/a/fakecc.mod"
printf 'package b;\nint bv(void) { return 2; }\n' \
    >"$MVSROOT/example.com/b/b.c"
printf 'module example.com/b\nrequire example.com/c v1.5.0\n' \
    >"$MVSROOT/example.com/b/fakecc.mod"
printf 'package c;\nint cv(void) { return 12; }\n' \
    >"$MVSROOT/example.com/c@v1.2.0/c.c"
printf 'package c;\nint cv(void) { return 15; }\n' \
    >"$MVSROOT/example.com/c@v1.5.0/c.c"
printf 'package c2;\nint cv2(void) { return 20; }\n' \
    >"$MVSROOT/example.com/c@v2.0.0/c.c"
MVS_WIN=$(cd "$MVSROOT" && (pwd -W 2>/dev/null || pwd))
OLD_PKG="$FAKECC_PKG"
export FAKECC_PKG="$MVS_WIN"
cat >"$TMP/mvs.c" <<'EOF'
package main;
import "example.com/a";
import "example.com/b";
import "example.com/c";
int main(void) { return a.av() + b.bv() + c.cv(); }
EOF
run_expect 18 "$TMP/mvs.c" --offline

# --- different major versions are different modules -------------------
cat >"$TMP/major.mod" <<'EOF'
module example.com/me/app
require example.com/c v1.5.0
require example.com/c/v2 v2.0.0
EOF
cat >"$TMP/major.c" <<'EOF'
package main;
import "example.com/c";
import "example.com/c/v2";
int main(void) { return c.cv() * 10 + c2.cv2(); }
EOF
run_expect 170 "$TMP/major.c" --offline --modfile="$TMP/major.mod"

# --- exclude drops that exact version from the graph ------------------
cat >"$TMP/excl.mod" <<'EOF'
module example.com/me/app
require example.com/c v1.2.0
exclude example.com/c v1.5.0
EOF
cat >"$TMP/excl.c" <<'EOF'
package main;
import "example.com/a";
import "example.com/b";
import "example.com/c";
int main(void) { return a.av() + b.bv() + c.cv(); }
EOF
run_expect 15 "$TMP/excl.c" --offline --modfile="$TMP/excl.mod"

# --- fakecc.sum records and verifies downloaded content ---------------
cat >"$TMP/sum.mod" <<'EOF'
module example.com/me/sum
require fake.example.com/acme/hello v1.0.0
EOF
cat >"$TMP/sum.c" <<'EOF'
package main;
import "fake.example.com/acme/hello";
int main(void) { return hello.value(); }
EOF
run_expect 7 "$TMP/sum.c" --modfile="$TMP/sum.mod" --pkg-cache="$TMP/sumcache"
[ -f "$TMP/fakecc.sum" ] || fail "fakecc.sum created next to fakecc.mod"
grep -q "hello v1.0.0 h1:" "$TMP/fakecc.sum" || fail "fakecc.sum records hello"
printf 'package hello;\nint value(void) { return 9; }\n' \
    >"$TMP/sumcache/fake.example.com/acme/hello@v1.0.0/hello.c"
if "$FAKECC" --modfile="$TMP/sum.mod" --pkg-cache="$TMP/sumcache" \
        "$TMP/sum.c" -o "$TMP/sum.exe" >"$TMP/sum.log" 2>&1; then
    fail "checksum mismatch not detected"
else
    pass "checksum mismatch detected"
fi

# --- fakecc mod tidy writes direct and indirect requires --------------
TIDY="$TMP/tidy"
TIDYROOT="$TMP/tidyroot"
mkdir -p "$TIDY" "$TIDYROOT/example.com/a@v1.0.0" \
         "$TIDYROOT/example.com/c@v1.2.0"
printf 'package a;\nint av(void) { return 1; }\n' \
    >"$TIDYROOT/example.com/a@v1.0.0/a.c"
printf 'module example.com/a\nrequire example.com/c v1.2.0\n' \
    >"$TIDYROOT/example.com/a@v1.0.0/fakecc.mod"
printf 'package c;\nint cv(void) { return 12; }\n' \
    >"$TIDYROOT/example.com/c@v1.2.0/c.c"
cat >"$TIDY/fakecc.mod" <<'EOF'
module example.com/me/tidy
require example.com/a v1.0.0
EOF
cat >"$TIDY/main.c" <<'EOF'
package main;
import "example.com/a";
int main(void) { return a.av(); }
EOF
TIDY_WIN=$(cd "$TIDYROOT" && (pwd -W 2>/dev/null || pwd))
export FAKECC_PKG="$TIDY_WIN"
( cd "$TIDY" && "$FAKECC" mod tidy --offline ) >"$TMP/tidy.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/tidy.log" >&2; fail "fakecc mod tidy"; }
grep -q "example.com/a v1.0.0" "$TIDY/fakecc.mod" \
    || fail "tidy writes the direct require"
grep -q "example.com/c v1.2.0 // indirect" "$TIDY/fakecc.mod" \
    || fail "tidy marks the indirect require"
( cd "$TIDY" && "$FAKECC" mod graph --offline ) \
    | grep -q "example.com/a example.com/c@v1.2.0" || fail "fakecc mod graph edge"
( cd "$TIDY" && "$FAKECC" mod list --offline ) \
    | grep -q "example.com/c v1.2.0" || fail "fakecc mod list shows the build list"
run_expect 1 "$TIDY/main.c" --offline --modfile="$TIDY/fakecc.mod"
# --- subdirectory packages inside one module ---------------------------
# One repository, several packages in subdirectories: the module path is
# the prefix and every subdirectory below it is a package of its own.
SUBROOT="$TMP/subroot"
SUBREPO="$SUBROOT/github.com/esrrhs/fakecc@v1.0.0"
mkdir -p "$SUBREPO/package/json" "$SUBREPO/package/xml" "$SUBREPO/internal/util"
printf 'module github.com/esrrhs/fakecc\n' >"$SUBREPO/fakecc.mod"
printf 'package json;\nimport "github.com/esrrhs/fakecc/internal/util";\nint json_ok(void) { return util.util_ok() + 4; }\n' \
    >"$SUBREPO/package/json/json.c"
printf 'package xml;\nint xml_ok(void) { return 11; }\n' \
    >"$SUBREPO/package/xml/xml.c"
printf 'package util;\nint util_ok(void) { return 3; }\n' \
    >"$SUBREPO/internal/util/util.c"
SUB_WIN=$(cd "$SUBROOT" && (pwd -W 2>/dev/null || pwd))
export FAKECC_PKG="$SUB_WIN"
SUBMOD="$TMP/submod"
mkdir -p "$SUBMOD"
cat >"$SUBMOD/sub.c" <<'EOF'
package main;
import "github.com/esrrhs/fakecc/package/json";
import xmlpkg "github.com/esrrhs/fakecc/package/xml";
int main(void) {
    if (json.json_ok() != 7) return 1;
    if (xmlpkg.xml_ok() != 11) return 2;
    return 0;
}
EOF
cat >"$SUBMOD/fakecc.mod" <<'EOF'
module example.com/me/app
require github.com/esrrhs/fakecc v1.0.0
EOF
run_expect 0 "$SUBMOD/sub.c" --offline --modfile="$SUBMOD/fakecc.mod"
# Go's internal rule: a package inside the module may import internal/util,
# code outside the module may not.
cat >"$SUBMOD/internal.c" <<'EOF'
package main;
import "github.com/esrrhs/fakecc/internal/util";
int main(void) { return util.util_ok(); }
EOF
( cd "$SUBMOD" && "$FAKECC" internal.c --offline -o "$TMP/internal.exe" ) \
    >"$TMP/internal.log" 2>&1 \
    && fail "importing another module's internal package must be rejected"
grep -q "use of internal package" "$TMP/internal.log" \
    || fail "internal import is reported"
# One require covers every subpackage: the build list has a single entry.
( cd "$SUBMOD" && "$FAKECC" mod list --offline ) \
    | grep -q "^github.com/esrrhs/fakecc v1.0.0$" \
    || fail "subpackage imports share one module entry"

# Subpackages of the main module itself resolve below its own directory and
# are not module requirements (no self-download, no build-list entry).
SUBAPP="$TMP/subapp"
mkdir -p "$SUBAPP/util" "$SUBAPP/package/json"
printf 'module example.com/me/app\n' >"$SUBAPP/fakecc.mod"
printf 'package util;\nint u(void) { return 4; }\n' >"$SUBAPP/util/util.c"
printf 'package json;\nint j(void) { return 5; }\n' \
    >"$SUBAPP/package/json/json.c"
cat >"$SUBAPP/main.c" <<'EOF'
package main;
import "example.com/me/app/util";
import "example.com/me/app/package/json";
int main(void) {
    if (util.u() != 4) return 1;
    if (json.j() != 5) return 2;
    return 0;
}
EOF
( cd "$SUBAPP" && "$FAKECC" main.c --offline -o "$TMP/subapp.exe" ) \
    >"$TMP/subapp.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/subapp.log" >&2; fail "main module subpackage"; }
"$TMP/subapp.exe" || fail "main module subpackage run"
( cd "$SUBAPP" && "$FAKECC" mod list --offline ) | grep -q "example.com/me/app (main)" \
    || fail "main module owns its subpackages"

# A downloaded module whose fakecc.mod declares another path is rejected:
# its sources cannot belong to the import path it was selected for.
BADROOT="$TMP/badroot"
mkdir -p "$BADROOT/github.com/acme/wrong@v1.0.0"
printf 'module github.com/acme/other\n' >"$BADROOT/github.com/acme/wrong@v1.0.0/fakecc.mod"
printf 'package wrong;\nint w(void) { return 1; }\n' \
    >"$BADROOT/github.com/acme/wrong@v1.0.0/wrong.c"
BAD_WIN=$(cd "$BADROOT" && (pwd -W 2>/dev/null || pwd))
cat >"$TMP/bad.c" <<'EOF'
package main;
import "github.com/acme/wrong";
int main(void) { return wrong.w(); }
EOF
printf 'module example.com/me/app\nrequire github.com/acme/wrong v1.0.0\n' \
    >"$TMP/bad.mod"
( cd "$TMP" && FAKECC_PKG="$BAD_WIN" "$FAKECC" bad.c --offline \
    --modfile="$TMP/bad.mod" -o "$TMP/bad.exe" ) >"$TMP/bad.log" 2>&1 \
    && fail "mismatched module declaration must not compile"
grep -q "declares its path as" "$TMP/bad.log" \
    || fail "mismatched module declaration is reported"

export FAKECC_PKG="$OLD_PKG"

if [ "$FAIL" -ne 0 ]; then
    echo "pkg import e2e: FAILED" >&2
    exit 1
fi
echo "pkg import e2e: all checks passed"
