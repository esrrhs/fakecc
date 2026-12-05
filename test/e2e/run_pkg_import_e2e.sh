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

REPO_PATH=$(cd "$TMP/fakerepo" && (pwd -W 2>/dev/null || pwd))
case "$REPO_PATH" in
    /*) REPO_URL="file://$REPO_PATH" ;;
    *)  REPO_URL="file:///$REPO_PATH" ;;
esac
export GIT_CONFIG_COUNT=1
export GIT_CONFIG_KEY_0="url.${REPO_URL}.insteadOf"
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
[ -f "$CACHE/fake.example.com/acme/hello@v1.0/hello.c" ] \
    || fail "versioned cache key repo@v1.0"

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
mkdir -p "$TMP/mod/localmath" "$TMP/modcache/github.com/acme/hello@v1.0"
cat >"$TMP/mod/localmath/math.c" <<'EOF'
package math;
int add(int a, int b) { return 99; }
EOF
cat >"$TMP/modcache/github.com/acme/hello@v1.0/hello.c" <<'EOF'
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

if [ "$FAIL" -ne 0 ]; then
    echo "pkg import e2e: FAILED" >&2
    exit 1
fi
echo "pkg import e2e: all checks passed"
