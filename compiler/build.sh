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
#                      in an installation. By default, the seed is the release
#                      below, which is downloaded once into build/seed.
#   BAF_BUILD_VERSION  The version to build. By default, it comes from Git.
#   LLVM_CONFIG        The llvm-config of the LLVM to link with.
#   LLD_LIB_DIR        On macOS, the directory of LLD's libraries. By default,
#                      that of LLVM or of Homebrew's lld.
set -euo pipefail

# The release that is the seed, and the SHA-256 sums of its archives.
SEED_VERSION=0.0.9
SEED_SHA256_x86_64=5db5b994245b4ea0f6be6aa4cc7cada231deeed8b6c8a233aef63dea690250d6
SEED_SHA256_aarch64=eb5ea96cdec6b38110224f8bcda949b5921aee292247b1246ca468a177b8d21f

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

SYSTEM="$(uname -s)"
if [[ "$SYSTEM" == Darwin && -z "${LLVM_CONFIG:-}" ]] && command -v brew >/dev/null; then
    LLVM_CONFIG="$(brew --prefix llvm)/bin/llvm-config"
    [[ -x "$LLVM_CONFIG" ]] || die "Homebrew's LLVM is not installed; run: brew install llvm lld"
fi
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

download_seed() {
    local arch dir name sum url
    [[ "$SYSTEM" != Darwin ]] || die "no release for macOS to build with; set BAF_SEED (see compiler/bootstrap_macos.sh)"
    arch="$(uname -m)"
    case "$arch" in
        x86_64) sum="$SEED_SHA256_x86_64" ;;
        aarch64) sum="$SEED_SHA256_aarch64" ;;
        *) die "no release for $arch to build with; set BAF_SEED" ;;
    esac
    name="baf-$SEED_VERSION-linux-$arch"
    dir="$BUILD/seed/$name"
    SEED="$dir/bin/baf"
    [[ ! -x "$SEED" ]] || return 0
    url="https://github.com/baflang/baf/releases/download/v$SEED_VERSION/$name.tar.gz"
    echo "Downloading the seed from $url"
    rm -rf "$dir" "$dir.new"
    mkdir -p "$dir.new"
    if command -v curl >/dev/null; then
        curl -fsSL "$url" -o "$dir.new/archive"
    else
        wget -qO "$dir.new/archive" "$url"
    fi || die "cannot download the seed; set BAF_SEED to use an installed Baf"
    echo "$sum  $dir.new/archive" | sha256sum -c - >/dev/null || die "the seed has the wrong SHA-256 sum"
    tar -xzf "$dir.new/archive" -C "$dir.new"
    # Keeps baf test out of the seed's standard library, as a project of its own.
    echo 'name = "seed"' >"$dir.new/$name/baf.toml"
    mv "$dir.new/$name" "$dir"
    rm -rf "$dir.new"
}

if [[ -n "${BAF_SEED:-}" ]]; then
    SEED="$(realpath "$BAF_SEED")"
else
    download_seed
fi
SEED_STD="$(dirname "$SEED")/../share/baf/std"
[[ -d "$SEED_STD" ]] || SEED_STD="$(dirname "$SEED")/../std"
[[ -d "$SEED_STD" ]] || die "$SEED has no standard library next to it"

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
# The sed of macOS needs a suffix for the original.
sed -i.old "s/^const version str = .*/const version str = \"$VERSION\"/" "$SOURCE/compiler/driver/version.baf"
rm "$SOURCE/compiler/driver/version.baf.old"

# Writes the manifest for a compiler that is linked with the dynamic LLVM of macOS.
write_macos_manifest() {
    local lld="${LLD_LIB_DIR:-$LIB_DIR}"
    [[ "$1" != true ]] || die "--static is not supported on macOS"
    if [[ ! -e "$lld/liblldMachO.dylib" && ! -e "$lld/liblldMachO.a" ]] && command -v brew >/dev/null; then
        lld="$(brew --prefix lld)/lib"
    fi
    [[ -e "$lld/liblldMachO.dylib" || -e "$lld/liblldMachO.a" ]] ||
        die "cannot find liblldMachO; run brew install lld, or set LLD_LIB_DIR"
    cat >"$SOURCE/baf.toml" <<EOF
name = "baf"

[link]
search = $(toml_list "$LIB_DIR" "$lld")

[link.libraries]
LLVM = ["LLVM"]
lldMachO = ["lldMachO", "c++"]
EOF
}

# Writes the manifest for a compiler that is linked statically or not.
write_manifest() {
    if [[ "$SYSTEM" == Darwin ]]; then
        write_macos_manifest "$1"
        return
    fi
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
write_manifest false # links faster
BAF_STD_DIR="$SEED_STD" "$SEED" build --debug compiler -o "$BUILD/stage1"
write_manifest "$STATIC"
BAF_STD_DIR="$ROOT/std" "$BUILD/stage1" build "$PROFILE" "$STRIP" compiler -o "$OUT.new"
mv -f "$OUT.new" "$OUT"
echo "Built $OUT"
