#!/usr/bin/env bash
# Builds the compiler from this checkout as build/baf.
#
# Baf is written in Baf, so this takes an older Baf compiler, the seed. It
# compiles this source with its own standard library, and the result compiles
# the source again with the current one.
#
# Options:
#   --debug     Build a debug compiler. Its own build is faster.
#   --static    Link LLVM, LLD and the C library statically, for a release.
#   --strip     Leave out debug info.
#   -o FILE     Write the compiler to FILE.
#
# Environment:
#   BAF_SEED           A compiler to use as the seed, with its std next to it as
#                      in an installation. By default, the seed is the last one
#                      written in C++, which is built once into build/seed.
#   BAF_BUILD_VERSION  The version to build. By default, it comes from Git.
#   LLVM_CONFIG        The llvm-config of the LLVM to link with.
set -euo pipefail

# The commit that has the seed's source: the last one with the C++ compiler.
SEED_COMMIT=5b011ddd33fb1aa1e91b6d25b7dd285e40082890

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
PROFILE=--optimized
STATIC=false
OUT="$BUILD/baf"
STRIP=--no-strip

die() {
    echo "build.sh: $*" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --debug) PROFILE=--debug ;;
        --static) STATIC=true ;;
        --strip) STRIP=--strip ;;
        -o)
            [[ $# -ge 2 ]] || die "missing argument after -o"
            # The realpath of BusyBox does not take a file that does not exist.
            mkdir -p "$(dirname "$2")"
            OUT="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
            shift
            ;;
        *) die "unknown option '$1'" ;;
    esac
    shift
done

LLVM_CONFIG="${LLVM_CONFIG:-$(command -v llvm-config-23 || command -v llvm23-config || command -v llvm-config || true)}"
[[ -n "$LLVM_CONFIG" ]] || die "llvm-config is not in PATH; install the LLVM 23 development files or set LLVM_CONFIG"
LLVM_VERSION="$("$LLVM_CONFIG" --version)"
[[ "$LLVM_VERSION" == 23.* ]] || die "$LLVM_CONFIG is of LLVM $LLVM_VERSION, but Baf needs LLVM 23"
LIB_DIR="$("$LLVM_CONFIG" --libdir)"

# Git in a container refuses a checkout of another user without this.
git_here() {
    git -c safe.directory='*' -C "$ROOT" "$@"
}

find_version() {
    if [[ -n "${BAF_BUILD_VERSION:-}" ]]; then
        echo "$BAF_BUILD_VERSION"
        return
    fi
    local described
    described="$(git_here describe --tags --match 'v[0-9]*.[0-9]*.[0-9]*' --always --dirty 2>/dev/null || true)"
    if [[ "$described" =~ ^v([0-9]+\.[0-9]+\.[0-9]+(-[0-9]+-g[0-9a-f]+)?(-dirty)?)$ ]]; then
        echo "${BASH_REMATCH[1]}"
    elif [[ "$described" =~ ^[0-9a-f]+(-dirty)?$ ]]; then
        echo "0.0.0-dev-$described"
    else
        echo "0.0.0-dev"
    fi
}
VERSION="$(find_version)"
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?$ ]] || die "invalid version '$VERSION'"

build_seed() {
    local dir="$BUILD/seed/$SEED_COMMIT"
    SEED="$dir/build/compiler/baf"
    SEED_STD="$dir/std"
    [[ ! -e "$dir/done" ]] || return 0
    command -v cmake >/dev/null || die "the first build needs cmake and a C++23 compiler for the seed; or set BAF_SEED"
    if ! git_here cat-file -e "$SEED_COMMIT^{commit}" 2>/dev/null; then
        git_here fetch --depth 1 origin "$SEED_COMMIT" || die "cannot fetch the seed's commit $SEED_COMMIT"
    fi
    echo "Building the seed from $SEED_COMMIT"
    rm -rf "$dir"
    mkdir -p "$dir"
    git_here archive "$SEED_COMMIT" CMakeLists.txt LICENSE baf.toml compiler std tests/cli | tar -x -C "$dir"
    local args=(
        -S "$dir" -B "$dir/build" -DCMAKE_BUILD_TYPE=Release "-DLLVM_DIR=$("$LLVM_CONFIG" --cmakedir)"
    )
    if [[ -d "$LIB_DIR/cmake/lld" ]]; then
        args+=("-DLLD_DIR=$LIB_DIR/cmake/lld")
    fi
    if command -v ninja >/dev/null; then
        args+=(-G Ninja)
    fi
    BAF_BUILD_VERSION=0.0.0-seed cmake "${args[@]}"
    cmake --build "$dir/build" --target baf --parallel
    touch "$dir/done"
}

if [[ -n "${BAF_SEED:-}" ]]; then
    SEED="$(realpath "$BAF_SEED")"
    SEED_STD="$(dirname "$SEED")/../share/baf/std"
    [[ -d "$SEED_STD" ]] || SEED_STD="$(dirname "$SEED")/../std"
    [[ -d "$SEED_STD" ]] || die "$BAF_SEED has no standard library next to it"
else
    build_seed
fi

# Prints names as a TOML list.
toml_list() {
    printf '['
    printf '"%s", ' "$@"
    printf ']'
}

# Compile a copy of the source that has the version and says how to link.
SOURCE="$BUILD/source"
rm -rf "$SOURCE"
mkdir -p "$SOURCE" "$(dirname "$OUT")"
cp -R "$ROOT/compiler" "$SOURCE/compiler"
sed -i "s/^const version str = .*/const version str = \"$VERSION\"/" "$SOURCE/compiler/driver/version.baf"

# Writes the manifest for a compiler that is linked statically or not.
write_manifest() {
    local static="$1" library libraries=(LLVM) lld_libraries=() search=("$LIB_DIR") system=""
    # Fails without static libraries.
    system="$("$LLVM_CONFIG" --link-static --system-libs 2>/dev/null)" || [[ "$static" != true ]] ||
        die "$LLVM_CONFIG has no static libraries"
    if [[ "$static" == true ]]; then
        libraries=()
        for library in "$LIB_DIR"/libLLVM*.a; do
            library="$(basename "$library" .a)"
            libraries+=("${library#lib}")
        done
        for library in $system; do
            libraries+=("${library#-l}")
        done
    fi
    if [[ "$static" == true || ! -e "$LIB_DIR/liblldELF.so" && ! -e /usr/lib/liblldELF.so ]]; then
        # C++ in static libraries needs the libraries of the C++ compiler.
        search+=("$(dirname "$(find_file libstdc++.a)")" "$(dirname "$(find_file libgcc.a)")")
        lld_libraries=(stdc++ gcc_eh gcc m)
        # LLD compresses debug info with these if LLVM has them.
        for library in $system; do
            case "$library" in
                -lz | -lzstd) lld_libraries+=("${library#-l}") ;;
            esac
        done
        if [[ "$static" == true ]]; then
            lld_libraries+=("$(find_file crtbeginT.o)" "$(find_file crtend.o)")
        fi
    fi
    cat >"$SOURCE/baf.toml" <<EOF
name = "baf"

[link]
static = $static
search = $(toml_list "${search[@]}")

[link.libraries]
LLVM = $(toml_list "${libraries[@]}")
lldELF = $(toml_list lldELF "${lld_libraries[@]}")
EOF
}

find_file() {
    "${CXX:-c++}" "-print-file-name=$1"
}

cd "$SOURCE"
echo "Building baf $VERSION"
# The runtime of the seed crashes in static programs that use the C library.
write_manifest false
BAF_STD_DIR="$SEED_STD" "$SEED" build --debug compiler -o "$BUILD/stage1"
write_manifest "$STATIC"
BAF_STD_DIR="$ROOT/std" "$BUILD/stage1" build "$PROFILE" "$STRIP" compiler -o "$OUT.new"
mv -f "$OUT.new" "$OUT"
echo "Built $OUT"
