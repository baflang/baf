# Sourced by each script in tests/cli, with that script's arguments:
#
#     tests/cli/<topic>.sh [BAF_BIN]
#
# BAF_BIN defaults to build/compiler/baf in this checkout. Each script starts
# in the repository root, where the root baf.toml names the project "baf", so
# source locations in panics read baf/tests/e2e/.... It gets a fresh
# $tmp_dir, removed when it exits, and enter_project makes that directory a
# project named "baf_e2e" and moves into it.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BAF_BIN="$(realpath "${1:-$REPO_DIR/build/compiler/baf}")"
if [[ ! -x "$BAF_BIN" ]]; then
    echo "$(basename "$0"): compiler not found at $BAF_BIN; build it or pass its path as the first argument" >&2
    exit 2
fi
E2E_DIR="$REPO_DIR/tests/e2e"
STD_DIR="$REPO_DIR/std"
export BAF_STD_DIR="$STD_DIR"
cd "$REPO_DIR"

tmp_dir="$(mktemp -d /tmp/baf_cli_XXXXXX)"
trap 'rm -rf "$tmp_dir"' EXIT

enter_project() {
    cd "$tmp_dir"
    printf "name = 'baf_e2e' # Project-local import prefix.\n" > baf.toml
}

# run_case FILE EXPECTED [PROFILE_FLAG [LABEL]] runs FILE and compares its
# standard output with EXPECTED.
run_case() {
    local file="$1"
    local expected="$2"
    local profile_flag="${3:-}"
    local label="${4:-debug}"

    local out
    if [[ -n "$profile_flag" ]]; then
        out="$("$BAF_BIN" run "$file" "$profile_flag")"
    else
        out="$("$BAF_BIN" run "$file")"
    fi

    if [[ "$out" != "$expected" ]]; then
        echo "FAIL ($label) $file:"
        echo "--- expected ---"
        printf '%s\n' "$expected"
        echo "--- got ---"
        printf '%s\n' "$out"
        exit 1
    fi
    echo "PASS ($label) $(basename "$file")"
}
