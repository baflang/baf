#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

BUILD_DIR="${BUILD_DIR:-$REPO_ROOT/build}"
OUT_DIR="${OUT_DIR:-$BUILD_DIR}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
BAF_STATIC_LLVM="${BAF_STATIC_LLVM:-OFF}"
BAF_STATIC_EXE="${BAF_STATIC_EXE:-OFF}"

for cmd in cmake cpack; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "Error: '$cmd' is required but was not found in PATH." >&2
        exit 1
    fi
done

CMAKE_ARGS=(-S "$REPO_ROOT" -B "$BUILD_DIR" "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}" "-DBAF_STATIC_LLVM=${BAF_STATIC_LLVM}" "-DBAF_STATIC_EXE=${BAF_STATIC_EXE}")
if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]] && command -v ninja >/dev/null 2>&1; then
    CMAKE_ARGS+=(-G Ninja)
fi
if [[ -n "${LLVM_DIR:-}" ]]; then
    CMAKE_ARGS+=("-DLLVM_DIR=${LLVM_DIR}")
fi
if [[ -n "${LLD_DIR:-}" ]]; then
    CMAKE_ARGS+=("-DLLD_DIR=${LLD_DIR}")
fi

echo "Configuring CMake in ${BUILD_DIR} (${BUILD_TYPE}, BAF_STATIC_LLVM=${BAF_STATIC_LLVM}, BAF_STATIC_EXE=${BAF_STATIC_EXE})..."
cmake "${CMAKE_ARGS[@]}"

echo "Building baf..."
cmake --build "$BUILD_DIR" --target baf --parallel

mkdir -p "$OUT_DIR"
echo "Packaging tarball with CPack..."
cpack --config "$BUILD_DIR/CPackConfig.cmake" -B "$OUT_DIR"

TARBALL="$(ls -t "$OUT_DIR"/baf-*.tar.gz | head -n 1)"
if [[ -z "$TARBALL" || ! -f "$TARBALL" ]]; then
    echo "Error: expected packaged .tar.gz in '$OUT_DIR'." >&2
    exit 1
fi

echo "Created package: $TARBALL"
tar -tzf "$TARBALL"
