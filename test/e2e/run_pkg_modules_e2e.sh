#!/usr/bin/env bash
# Module workflows beyond plain imports: branch/commit pins become
# pseudo-versions, modules that live in a repository subdirectory use
# "<subdir>/vX.Y.Z" tags, `fakecc get` upgrades/downgrades, strict semver
# rules are enforced, and the cache is hashed and case-escaped.
#
# The "remote" host is a local git repository wired up with git's insteadOf,
# so the real clone -> cache -> compile path runs without network access.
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

# Compile with a source that must be rejected, and check the diagnostic.
expect_error() {
    local what=$1 pattern=$2 src=$3
    shift 3
    if "$FAKECC" "$@" "$src" -o "$TMP/reject.exe" >"$TMP/reject.log" 2>&1; then
        fail "$what must not compile"
        return
    fi
    grep -q "$pattern" "$TMP/reject.log" || {
        sed -n '1,5p' "$TMP/reject.log" >&2
        fail "$what diagnostic"
    }
    pass "$what"
}

git_init() {
    git -C "$1" init -q
    git -C "$1" add -A
    git -C "$1" -c user.email=test@example.com -c user.name=test commit -qm init
}

# Absolute native path of a repository, used as the insteadOf target.
# Git accepts a local path as a remote, which avoids the file:// spelling
# differences between Git Bash (/c/...), MSYS2 (D:/...) and POSIX hosts.
url_of() {
    local p
    if p=$(cd "$1" && pwd -W 2>/dev/null); then
        :
    elif command -v cygpath >/dev/null 2>&1; then
        p=$(cd "$1" && cygpath -m "$(pwd)")
    else
        p=$(cd "$1" && pwd)
    fi
    case "$p" in
        /[A-Za-z]:/*) p=${p#/} ;;
    esac
    printf '%s' "$p"
}

# --- one repository: root module, subdirectory module, branch ----------
REPO="$TMP/repo"
mkdir -p "$REPO/ext"
printf 'module fake.example.com/acme/lib\n' >"$REPO/fakecc.mod"
printf 'package lib;\nint l(void) { return 1; }\n' >"$REPO/lib.c"
printf 'module fake.example.com/acme/lib/ext\n' >"$REPO/ext/fakecc.mod"
printf 'package ext;\nint e(void) { return 4; }\n' >"$REPO/ext/ext.c"
git_init "$REPO"
git -C "$REPO" tag v1.0.0
git -C "$REPO" tag ext/v1.0.0
git -C "$REPO" tag v1.1.0
git -C "$REPO" branch -m main

UPPER="$TMP/upper"
mkdir -p "$UPPER"
printf 'module fake.example.com/Acme/Lib\n' >"$UPPER/fakecc.mod"
printf 'package lib;\nint u(void) { return 6; }\n' >"$UPPER/lib.c"
git_init "$UPPER"
git -C "$UPPER" tag v1.0.0

export GIT_CONFIG_COUNT=2
export GIT_CONFIG_KEY_0="url.$(url_of "$REPO").insteadOf"
export GIT_CONFIG_VALUE_0="https://fake.example.com/acme/lib"
export GIT_CONFIG_KEY_1="url.$(url_of "$UPPER").insteadOf"
export GIT_CONFIG_VALUE_1="https://fake.example.com/Acme/Lib"

CACHE="$TMP/cache"
APP="$TMP/app"
mkdir -p "$APP"

# --- a module in a subdirectory is released under "<subdir>/vX.Y.Z" -----
cat >"$APP/fakecc.mod" <<'EOF'
module example.com/me/app
require fake.example.com/acme/lib/ext v1.0.0
EOF
cat >"$APP/sub.c" <<'EOF'
package main;
import "fake.example.com/acme/lib/ext";
int main(void) { return ext.e(); }
EOF
( cd "$APP" && "$FAKECC" sub.c --pkg-cache="$CACHE" -o "$TMP/sub.exe" ) \
    >"$TMP/sub.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/sub.log" >&2; fail "subdirectory module compile"; }
"$TMP/sub.exe"
[ "$?" = "4" ] || fail "subdirectory module run"
[ -f "$CACHE/fake.example.com/acme/lib/ext@v1.0.0/ext/ext.c" ] \
    || fail "subdirectory module checked out from the repository"
( cd "$APP" && "$FAKECC" mod list --pkg-cache="$CACHE" ) \
    | grep -q "^fake.example.com/acme/lib/ext v1.0.0$" \
    || fail "subdirectory module is its own build-list entry"

# --- a branch pin becomes the pseudo-version that pins its commit -------
cat >"$APP/fakecc.mod" <<'EOF'
module example.com/me/app
require fake.example.com/acme/lib v1.0.0
EOF
cat >"$APP/branch.c" <<'EOF'
package main;
import "fake.example.com/acme/lib@main";
int main(void) { return lib.l(); }
EOF
( cd "$APP" && "$FAKECC" branch.c --pkg-cache="$CACHE" -o "$TMP/branch.exe" ) \
    >"$TMP/branch.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/branch.log" >&2; fail "branch pin compile"; }
"$TMP/branch.exe"
[ "$?" = "1" ] || fail "branch pin run"
( cd "$APP" && "$FAKECC" mod list --pkg-cache="$CACHE" ) \
    | grep -Eq "^fake\.example\.com/acme/lib v1\.1\.1-0\.20[0-9]{12}-[0-9a-f]{12}$" \
    || fail "branch pin resolved to a pseudo-version"
( cd "$APP" && "$FAKECC" branch.c --pkg-cache="$CACHE" --offline \
    -o "$TMP/branch2.exe" ) >"$TMP/branch2.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/branch2.log" >&2; fail "offline pseudo-version reuse"; }
pass "pseudo-version memo reused offline"

# --- cache content is verified against its recorded checksum -----------
PSEUDO_DIR=$(ls -d "$CACHE"/fake.example.com/acme/lib@v1.1.1-0.* 2>/dev/null | head -1)
if [ -n "$PSEUDO_DIR" ]; then
    printf 'package lib;\nint l(void) { return 99; }\n' >"$PSEUDO_DIR/lib.c"
    ( cd "$APP" && "$FAKECC" branch.c --pkg-cache="$CACHE" \
        -o "$TMP/tamper.exe" ) >"$TMP/tamper.log" 2>&1 \
        && fail "tampered cache entry must not compile"
    grep -q "does not match its recorded checksum" "$TMP/tamper.log" \
        || fail "tampered cache entry is reported"
    pass "tampered cache entry detected"
else
    fail "pseudo-version cache entry not found"
fi

# --- module paths are case-escaped in the cache -------------------------
cat >"$APP/case.c" <<'EOF'
package main;
import "fake.example.com/Acme/Lib";
int main(void) { return lib.u(); }
EOF
rm -rf "$CACHE/fake.example.com"
printf 'module example.com/me/app\nrequire fake.example.com/Acme/Lib v1.0.0\n' \
    >"$APP/fakecc.mod"
( cd "$APP" && "$FAKECC" case.c --pkg-cache="$CACHE" -o "$TMP/case.exe" ) \
    >"$TMP/case.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/case.log" >&2; fail "case-escaped module compile"; }
"$TMP/case.exe"
[ "$?" = "6" ] || fail "case-escaped module run"
[ -d "$CACHE/fake.example.com/!acme/!lib@v1.0.0" ] \
    || fail "uppercase letters escaped as !<lower> in the cache"

# --- fakecc get: latest, upgrade, downgrade ----------------------------
GET="$TMP/get"
mkdir -p "$GET"
cat >"$GET/fakecc.mod" <<'EOF'
module example.com/me/get

require (
	fake.example.com/acme/lib v1.0.0
)
EOF
cat >"$GET/main.c" <<'EOF'
package main;
import "fake.example.com/acme/lib";
int main(void) { return lib.l(); }
EOF
( cd "$GET" && "$FAKECC" get fake.example.com/acme/lib@latest \
    --pkg-cache="$CACHE" ) >"$TMP/get.log" 2>&1 \
    || { sed -n '1,5p' "$TMP/get.log" >&2; fail "fakecc get @latest"; }
grep -q "fake.example.com/acme/lib v1.1.0" "$GET/fakecc.mod" \
    || fail "get @latest rewrites the require"
( cd "$GET" && "$FAKECC" main.c --pkg-cache="$CACHE" -o "$TMP/get.exe" ) \
    >"$TMP/getbuild.log" 2>&1 \
    || { sed -n '1,10p' "$TMP/getbuild.log" >&2; fail "build after fakecc get"; }
( cd "$GET" && "$FAKECC" get fake.example.com/acme/lib@v1.0.0 \
    --pkg-cache="$CACHE" ) >"$TMP/get.log" 2>&1 || fail "fakecc get downgrade"
grep -q "fake.example.com/acme/lib v1.0.0" "$GET/fakecc.mod" \
    || fail "get downgrade rewrites the require"
( cd "$GET" && "$FAKECC" get -u --pkg-cache="$CACHE" ) >"$TMP/get.log" 2>&1 \
    || fail "fakecc get -u"
grep -q "fake.example.com/acme/lib v1.1.0" "$GET/fakecc.mod" \
    || fail "get -u upgrades every require"
# A failed get must leave the module file untouched.
cp "$GET/fakecc.mod" "$TMP/get.before"
if ( cd "$GET" && "$FAKECC" get fake.example.com/acme/lib@v9.9.9 \
    --pkg-cache="$CACHE" --offline ) >"$TMP/get.log" 2>&1; then
    fail "get of an unreachable version must fail"
fi
if [ "$(cat "$GET/fakecc.mod")" != "$(cat "$TMP/get.before")" ]; then
    fail "failed get restores fakecc.mod"
fi

# --- strict semver rules ----------------------------------------------
STRICT="$TMP/strict"
mkdir -p "$STRICT/root/example.com/c@v1.5.0" "$STRICT/app"
printf 'package c;\nint cv(void) { return 15; }\n' \
    >"$STRICT/root/example.com/c@v1.5.0/c.c"
STRICT_WIN=$(cd "$STRICT/root" && (pwd -W 2>/dev/null || pwd))
cat >"$STRICT/app/m.c" <<'EOF'
package main;
int main(void) { return 0; }
EOF
export FAKECC_PKG="$STRICT_WIN"
for bad in "require example.com/c v2.0.0|needs a '/v2' path" \
           "require example.com/c v1.02.0|not a semantic version" \
           "require example.com/c v1.2.3+meta|not a semantic version" \
           "require example.com/c/v2 v1.5.0|carries the /v2 suffix"; do
    line=${bad%%|*}
    pattern=${bad#*|}
    printf 'module example.com/me/strict\n%s\n' "$line" \
        >"$STRICT/app/fakecc.mod"
    ( cd "$STRICT/app" && "$FAKECC" m.c --offline -o "$TMP/reject.exe" ) \
        >"$TMP/reject.log" 2>&1 && fail "$line must not compile"
    grep -q "$pattern" "$TMP/reject.log" || {
        sed -n '1,5p' "$TMP/reject.log" >&2
        fail "$line diagnostic"
    }
    pass "$line"
done
export FAKECC_PKG="${FAKECC_PKG_SAVED:-}"

# --- tidy drops requires nobody imports --------------------------------
TIDY="$TMP/tidy2"
TIDYROOT="$TMP/tidy2root"
mkdir -p "$TIDY" "$TIDYROOT/example.com/used@v1.0.0" \
         "$TIDYROOT/example.com/stale@v1.0.0"
printf 'package used;\nint u(void) { return 1; }\n' \
    >"$TIDYROOT/example.com/used@v1.0.0/used.c"
printf 'module example.com/used\n' >"$TIDYROOT/example.com/used@v1.0.0/fakecc.mod"
printf 'package stale;\nint s(void) { return 2; }\n' \
    >"$TIDYROOT/example.com/stale@v1.0.0/stale.c"
printf 'module example.com/stale\n' >"$TIDYROOT/example.com/stale@v1.0.0/fakecc.mod"
TIDY_WIN=$(cd "$TIDYROOT" && (pwd -W 2>/dev/null || pwd))
cat >"$TIDY/fakecc.mod" <<'EOF'
module example.com/me/tidy

require (
	example.com/used v1.0.0
	example.com/stale v1.0.0
)
EOF
cat >"$TIDY/main.c" <<'EOF'
package main;
import "example.com/used";
int main(void) { return used.u(); }
EOF
export FAKECC_PKG="$TIDY_WIN"
( cd "$TIDY" && "$FAKECC" mod tidy --offline ) >"$TMP/tidy.log" 2>&1 \
    || { sed -n '1,5p' "$TMP/tidy.log" >&2; fail "fakecc mod tidy"; }
grep -q "example.com/used v1.0.0" "$TIDY/fakecc.mod" \
    || fail "tidy keeps the imported module"
if grep -q "example.com/stale" "$TIDY/fakecc.mod"; then
    fail "tidy drops a require nothing imports"
fi

if [ "$FAIL" -ne 0 ]; then
    echo "pkg modules e2e: FAILED" >&2
    exit 1
fi
echo "pkg modules e2e: all checks passed"
