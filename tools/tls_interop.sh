#!/usr/bin/env bash
# Runs the std/net/tls tests against Go's crypto/tls and OpenSSL's s_server.
#
# Usage: tools/tls_interop.sh [BAF_BIN [baf test flags...]]
#
# Needs Go (to build tools/tls_interop_server.go, using only the standard
# library) and an openssl command with TLS 1.3 and X25519MLKEM768
# (OpenSSL 3.5 or later). Without these variables set, `baf test
# std/net/tls` skips the interop tests.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BAF_BIN="$(realpath "${1:-$SCRIPT_DIR/../build/compiler/baf}")"
shift || true

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

(cd "$work" && GOFLAGS=-mod=mod go build -o tls_interop_server "$SCRIPT_DIR/tls_interop_server.go")

export BAF_TLS_INTEROP_SERVER="$work/tls_interop_server"
export BAF_TLS_INTEROP_OPENSSL="$(command -v openssl)"
cd "$SCRIPT_DIR/.."
exec "$BAF_BIN" test std/net/tls "$@"
