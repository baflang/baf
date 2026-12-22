#!/usr/bin/env bash
set -uo pipefail

# Usage: run_all.sh [--acme-pebble] [BAF_BIN]
#
# Runs every suite that needs only a baf binary (all but the C++ unit tests,
# which ctest runs) and reports each one. Pass --acme-pebble to also run the
# opt-in Pebble ACME end-to-end suite via tools/acme_pebble.sh. The release
# workflow uses it to test the packaged compiler; in a build tree, ctest runs
# the same suites in parallel. BAF_BIN defaults to build/compiler/baf in this
# checkout.
TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$TESTS_DIR")"
RUN_ACME_PEBBLE=0
if [[ "${1:-}" == "--acme-pebble" ]]; then
    RUN_ACME_PEBBLE=1
    shift
fi
BAF_BIN="$(realpath "${1:-$REPO_DIR/build/compiler/baf}")"
if [[ ! -x "$BAF_BIN" ]]; then
    echo "run_all.sh: compiler not found at $BAF_BIN; build it or pass its path as the first argument" >&2
    exit 2
fi

failed=()
suite() {
    local name="$1"
    shift
    echo "=== $name"
    local start=$SECONDS
    if "$@"; then
        echo "=== $name passed in $((SECONDS - start)) s"
    else
        echo "=== $name FAILED"
        failed+=("$name")
    fi
}

std_tests() {
    (cd "$REPO_DIR" && BAF_STD_DIR="$REPO_DIR/std" "$BAF_BIN" test std "--$1")
}

suite "std (debug)" std_tests debug
suite "std (optimized)" std_tests optimized
suite errors bash "$TESTS_DIR/run_errors.sh" "$BAF_BIN"
suite programs bash "$TESTS_DIR/run_programs.sh" "$BAF_BIN"
for script in "$TESTS_DIR"/cli/*.sh; do
    [[ "$(basename "$script")" == lib.sh ]] && continue
    suite "cli/$(basename "$script" .sh)" bash "$script" "$BAF_BIN"
done
if [[ "$RUN_ACME_PEBBLE" -eq 1 ]]; then
    suite "acme-pebble" bash "$REPO_DIR/tools/acme_pebble.sh" "$BAF_BIN"
fi

if [[ ${#failed[@]} -gt 0 ]]; then
    echo "FAILED: ${failed[*]}"
    exit 1
fi
echo "all suites passed"
