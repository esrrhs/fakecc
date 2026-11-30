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
fail=0
for f in "$ROOT"/src/*.c; do
    name=$(basename "$f")
    if ! diff -B -q "$WORK/$name" "$ROOT/v0/$name" >/dev/null; then
        echo "v0/$name is out of date with src/$name" >&2
        diff -B -u "$ROOT/v0/$name" "$WORK/$name" | head -40 >&2
        fail=1
    fi
done
if [ "$fail" != 0 ]; then
    echo "src/ and v0/ disagree; edit src/ and refresh v0/ with v0/translate.py" >&2
    exit 1
fi
echo "src/ and v0/ match"
