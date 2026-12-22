#!/usr/bin/env bash
# Runs the opt-in ACME Pebble end-to-end tests in std/net/acme/autocert.
#
# Usage: tools/acme_pebble.sh [BAF_BIN [baf test flags...]]
#
# Tested against Pebble v2.10.3. Set BAF_ACME_PEBBLE to a pebble binary path,
# or ensure `pebble` is on PATH. Without BAF_ACME_PEBBLE set, `baf test std`
# skips the Pebble tests.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(dirname "$SCRIPT_DIR")"
BAF_BIN="$(realpath "${1:-$REPO_DIR/build/compiler/baf}")"
shift || true
if [[ ! -x "$BAF_BIN" ]]; then
    BAF_BIN="$(command -v baf)"
fi

PEBBLE_BIN="${BAF_ACME_PEBBLE:-$(command -v pebble || true)}"
if [[ -z "$PEBBLE_BIN" || ! -x "$PEBBLE_BIN" ]]; then
    echo "acme_pebble.sh: pebble binary not found; install Pebble (tested with v2.10.3) or set BAF_ACME_PEBBLE" >&2
    exit 2
fi

export BAF_ACME_PEBBLE="$PEBBLE_BIN"
export BAF_BIN
cd "$REPO_DIR"
exec env BAF_STD_DIR="$REPO_DIR/std" "$BAF_BIN" test net/acme/autocert "$@"
