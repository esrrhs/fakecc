#!/bin/bash
# Build and run the monocypher FakeCC port test.
# Usage: run.sh [path-to-fakecc] [OPT]
set -u

SCRIPT_DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" &> /dev/null && pwd )"
PROJECT_ROOT="$( cd "${SCRIPT_DIR}/../../../.." &> /dev/null && pwd )"

FAKECC="${1:-${PROJECT_ROOT}/build/fakecc}"
OPT="${2:--O1}"
if [ ! -x "${FAKECC}" ]; then
    echo "FAIL monocypher: fakecc not found at ${FAKECC}"
    exit 1
fi

SRC="${SCRIPT_DIR}/../monocypher.c"
TEST_SRC="${SCRIPT_DIR}/test_monocypher.c"
SAFE_OPT="${OPT#-}"
OUTPUT="${SCRIPT_DIR}/test_monocypher.${SAFE_OPT}.$$.bin"
trap 'rm -f "${OUTPUT}"' EXIT

if ! "${FAKECC}" "${OPT}" "${SRC}" "${TEST_SRC}" -o "${OUTPUT}" ; then
    echo "FAIL monocypher: compilation failed"
    exit 1
fi

if "${OUTPUT}"; then
    echo "PASS monocypher"
else
    echo "FAIL monocypher: program exited non-zero"
    exit 1
fi
