#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

PREFIX="${PREFIX:-$HOME/.local}"
INSTALL_DIR="${INSTALL_DIR:-}"
BUILD_DIR="${BUILD_DIR:-$REPO_ROOT/build}"
BUILD_TYPE="${BUILD_TYPE:-}"
BAF_STATIC_LLVM="${BAF_STATIC_LLVM:-}"

if ! command -v cmake >/dev/null 2>&1; then
    echo "Error: 'cmake' is required but was not found in PATH." >&2
    exit 1
fi

EXTRA_CMAKE_ARGS=()
if [[ -n "$BAF_STATIC_LLVM" ]]; then
    EXTRA_CMAKE_ARGS+=("-DBAF_STATIC_LLVM=${BAF_STATIC_LLVM}")
fi
if [[ -n "${LLVM_DIR:-}" ]]; then
    EXTRA_CMAKE_ARGS+=("-DLLVM_DIR=${LLVM_DIR}")
fi
if [[ -n "${LLD_DIR:-}" ]]; then
    EXTRA_CMAKE_ARGS+=("-DLLD_DIR=${LLD_DIR}")
fi

if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    CMAKE_ARGS=(-S "$REPO_ROOT" -B "$BUILD_DIR" "-DCMAKE_BUILD_TYPE=${BUILD_TYPE:-Release}" "${EXTRA_CMAKE_ARGS[@]}")
    if command -v ninja >/dev/null 2>&1; then
        CMAKE_ARGS+=(-G Ninja)
    fi
    echo "Configuring CMake in ${BUILD_DIR} (${BUILD_TYPE:-Release})..."
    cmake "${CMAKE_ARGS[@]}"
elif [[ -n "$BUILD_TYPE" || ${#EXTRA_CMAKE_ARGS[@]} -gt 0 ]]; then
    CMAKE_ARGS=(-S "$REPO_ROOT" -B "$BUILD_DIR")
    if [[ -n "$BUILD_TYPE" ]]; then
        CMAKE_ARGS+=("-DCMAKE_BUILD_TYPE=${BUILD_TYPE}")
    fi
    CMAKE_ARGS+=("${EXTRA_CMAKE_ARGS[@]}")
    echo "Reconfiguring CMake in ${BUILD_DIR}..."
    cmake "${CMAKE_ARGS[@]}"
fi

echo "Building baf..."
cmake --build "$BUILD_DIR" --target baf --parallel

BAF_BIN="$BUILD_DIR/compiler/baf"
if [[ ! -x "$BAF_BIN" ]]; then
    echo "Error: expected built compiler binary at '$BAF_BIN', but it was not found or is not executable." >&2
    exit 1
fi

if [[ -n "$INSTALL_DIR" ]]; then
    BIN_DIR="$INSTALL_DIR"
    STD_DEST="$(cd "$BIN_DIR/.." && pwd)/share/baf/std"
    mkdir -p "$BIN_DIR" "$STD_DEST"
    install -m 755 "$BAF_BIN" "$BIN_DIR/baf"
    install -m 644 "$REPO_ROOT/LICENSE" "$SCRIPT_DIR/TOMLPLUSPLUS-LICENSE.txt" "$(dirname "$STD_DEST")"
    rm -rf "$STD_DEST"
    cp -R "$REPO_ROOT/std" "$STD_DEST"
else
    BIN_DIR="$PREFIX/bin"
    STD_DEST="$PREFIX/share/baf/std"
    BAF_PRUNE_STDLIB=1 cmake --install "$BUILD_DIR" --prefix "$PREFIX"
fi

echo "Installed baf to $BIN_DIR/baf ($("$BIN_DIR/baf" version))"
echo "Installed std/ to $STD_DEST"

case ":$PATH:" in
    *":$BIN_DIR:"*) ;;
    *)
        echo "Note: '$BIN_DIR' is not in your PATH. Add it with:"
        echo "  export PATH=\"$BIN_DIR:\$PATH\""
        ;;
esac
