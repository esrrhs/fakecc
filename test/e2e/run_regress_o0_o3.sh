#!/usr/bin/env bash
# Run standalone compiler-bug regression tests across -O0, -O1, -O2, -O3.
set -euo pipefail

FAKECC=${1:-./build/fakecc}
SUITE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REG_DIR="$SUITE_DIR/cases/regress"
export FAKECC_PKG="$SUITE_DIR/pkg_fixtures${FAKECC_PKG:+:$FAKECC_PKG}"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

pass=0
fail=0
for opt in -O0 -O1 -O2 -O3; do
    for src in "$REG_DIR"/*.c; do
        name=$(basename "$src")
        expect=$(sed -n '1s|^// expect: *||p' "$src")
        bin="$WORK/${name%.c}_${opt#-}"
        if ! "$FAKECC" "$opt" "$src" -o "$bin"; then
            echo "FAIL compile $name ($opt)"
            fail=$((fail + 1))
            continue
        fi
        set +e
        "$bin"
        rc=$?
        set -e
        if [ "$rc" -ne "$expect" ]; then
            echo "FAIL run $name ($opt): got exit $rc, expected $expect"
            fail=$((fail + 1))
        else
            pass=$((pass + 1))
        fi
    done
done

echo "regress (-O0..-O3): $pass passed, $fail failed"
[ "$fail" -eq 0 ]
