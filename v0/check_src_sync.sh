#!/usr/bin/env bash
# Fail when committed v0/*.c drifts from src/*.c.
# Blank-only differences are ignored: translate.py does not preserve them.
# Usage: v0/check_src_sync.sh
set -euo pipefail
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
python3 - "$ROOT" "$WORK" << 'PY'
import os, sys
root, work = sys.argv[1], sys.argv[2]
sys.path.insert(0, os.path.join(root, "v0"))
import translate
src = os.path.join(root, "src")
files = sorted(f for f in os.listdir(src) if f.endswith(".c"))
for name in files:
    translate.translate_file(
        os.path.join(src, name),
        os.path.join(work, name),
        strip_types=(name != "ir.c"))
print(f"translated {len(files)} files", flush=True)
PY
# Normalize CRLF before compare: Windows checkouts / Python open() must not
# report a full-file drift against LF-committed v0/*.c.
norm() {
    # strip CR; blank-only drift is still ignored by diff -B below
    tr -d '\r' <"$1" >"$2"
}
fail=0
for f in "$ROOT"/src/*.c; do
    name=$(basename "$f")
    norm "$WORK/$name" "$WORK/$name.lf"
    norm "$ROOT/v0/$name" "$WORK/$name.committed.lf"
    if ! diff -B -q "$WORK/$name.lf" "$WORK/$name.committed.lf" >/dev/null; then
        echo "v0/$name is out of date with src/$name" >&2
        diff -B -u "$WORK/$name.committed.lf" "$WORK/$name.lf" | head -40 >&2
        fail=1
    fi
done
if [ "$fail" != 0 ]; then
    echo "src/ and v0/ disagree; edit src/ and refresh v0/ with v0/translate.py" >&2
    exit 1
fi
echo "src/ and v0/ match"
