#!/usr/bin/env bash
# Builds the archive of a release in OUT_DIR (default: build). See build.sh
# for more settings; its options, such as --static, can be given here.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
OUT_DIR="${OUT_DIR:-$ROOT/build}"

STAGING="$(mktemp -d)"
trap 'rm -rf "$STAGING"' EXIT
INSTALL_DIR="$STAGING/bin" "$SCRIPT_DIR/install.sh" --strip "$@"

version="$("$STAGING/bin/baf" version | cut -d ' ' -f 2)"
name="baf-$version-linux-$(uname -m)"
mkdir "$STAGING/$name"
mv "$STAGING/bin" "$STAGING/share" "$STAGING/$name"
mkdir -p "$OUT_DIR"
tar -czf "$OUT_DIR/$name.tar.gz" --owner=0 --group=0 -C "$STAGING" "$name"
echo "Created package: $OUT_DIR/$name.tar.gz"
