#!/bin/bash
# Build and run the lodepng FakeCC port test.
# Usage: run.sh [path-to-fakecc] [OPT]
set -u

SCRIPT_DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" &> /dev/null && pwd )"
PROJECT_ROOT="$( cd "${SCRIPT_DIR}/../../../.." &> /dev/null && pwd )"

FAKECC="${1:-${PROJECT_ROOT}/build/fakecc}"
OPT="${2:--O1}"
if [ ! -x "${FAKECC}" ]; then
    echo "FAIL lodepng: fakecc not found at ${FAKECC}"
    exit 1
fi

SRC="${SCRIPT_DIR}/../lodepng.c"
TEST_SRC="${SCRIPT_DIR}/test_lodepng.c"
SAFE_OPT="${OPT#-}"
OUTPUT="${SCRIPT_DIR}/test_lodepng.${SAFE_OPT}.$$.bin"
trap 'rm -f "${OUTPUT}"' EXIT

if ! "${FAKECC}" "${OPT}" "${SRC}" "${TEST_SRC}" -o "${OUTPUT}" -lc; then
    echo "FAIL lodepng: compilation failed"
    exit 1
fi

if "${OUTPUT}"; then
    echo "PASS lodepng"
else
    echo "FAIL lodepng: program exited non-zero"
    exit 1
fi
