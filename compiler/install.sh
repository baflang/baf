#!/usr/bin/env bash
# Builds the compiler from this checkout, and installs it with the standard
# library into PREFIX (default: ~/.local), or into INSTALL_DIR and the
# directory share/baf next to it. See build.sh for more settings; its options
# can be given here.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
BIN_DIR="${INSTALL_DIR:-${PREFIX:-$HOME/.local}/bin}"

"$SCRIPT_DIR/build.sh" "$@" -o "$ROOT/build/baf"

mkdir -p "$BIN_DIR"
BIN_DIR="$(cd "$BIN_DIR" && pwd)"
SHARE_DIR="$(dirname "$BIN_DIR")/share/baf"
mkdir -p "$SHARE_DIR"
install -m 755 "$ROOT/build/baf" "$BIN_DIR/baf.new"
mv -f "$BIN_DIR/baf.new" "$BIN_DIR/baf"
install -m 644 "$ROOT/LICENSE" "$SCRIPT_DIR/THIRD-PARTY-NOTICES.txt" "$SHARE_DIR"
rm -rf "$SHARE_DIR/std" "$SHARE_DIR"/runtime-* "$SHARE_DIR/TOMLPLUSPLUS-LICENSE.txt"
cp -R "$ROOT/std" "$SHARE_DIR/std"
BAF_STD_DIR="$SHARE_DIR/std" "$BIN_DIR/baf" install-runtime "$SHARE_DIR"

echo "Installed baf to $BIN_DIR/baf ($("$BIN_DIR/baf" version))"
echo "Installed std/ to $SHARE_DIR/std"

case ":$PATH:" in
    *":$BIN_DIR:"*) ;;
    *)
        echo "Note: '$BIN_DIR' is not in your PATH. Add it with:"
        echo "  export PATH=\"$BIN_DIR:\$PATH\""
        ;;
esac
