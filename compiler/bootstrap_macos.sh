#!/usr/bin/env bash
# Makes the first compiler for macOS on Apple silicon, which has no release yet
# that could be the seed of build.sh. This takes two steps:
#
#   compiler/bootstrap_macos.sh compile DIR   on Linux, after build.sh. Compiles
#                                             the compiler for macOS into DIR.
#   compiler/bootstrap_macos.sh link DIR      on the Mac. Links DIR/bin/baf.
#
# Then "BAF_SEED=DIR/bin/baf compiler/build.sh" builds the compiler on the Mac.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

compile() {
    local work source="$ROOT/build/source"
    work="$(mktemp -d)"
    trap "rm -rf '$work'" EXIT
    mkdir -p "$work/bin" "$work/sdk/usr/lib" "$DIR/share/baf"
    # Takes the place of the linker. Collects its inputs and the arguments.
    cat >"$work/bin/ld64.lld" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
skip=false
: >"$BOOTSTRAP_DIR/arguments"
for arg in "$@"; do
    if $skip; then
        skip=false
        continue
    fi
    case "$arg" in
        -o | -syslibroot) skip=true ;;
        -L*) ;;
        *)
            if [[ -f "$arg" ]]; then
                cp "$arg" "$BOOTSTRAP_DIR/"
                arg="$(basename "$arg")"
            fi
            echo "$arg" >>"$BOOTSTRAP_DIR/arguments"
            ;;
    esac
done
EOF
    chmod +x "$work/bin/ld64.lld"
    [[ -d "$source/compiler" ]] || {
        echo "bootstrap_macos.sh: run compiler/build.sh first" >&2
        exit 1
    }
    cp -R "$source/compiler" "$work/compiler"
    cat >"$work/baf.toml" <<'EOF'
name = "baf"

[link.libraries]
LLVM = ["LLVM"]
lldMachO = ["lldMachO", "c++"]
EOF
    (
        cd "$work"
        BOOTSTRAP_DIR="$DIR" SDKROOT="$work/sdk" PATH="$work/bin:$PATH" BAF_STD_DIR="$ROOT/std" \
            BAF_TARGET=arm64-apple-macosx11.0.0 "$ROOT/build/baf" build --optimized --no-strip compiler -o "$work/baf"
    )
    rm -rf "$DIR/share/baf/std"
    cp -R "$ROOT/std" "$DIR/share/baf/std"
}

link() {
    local arg args=()
    while IFS= read -r arg; do
        args+=("$arg")
    done <"$DIR/arguments"
    mkdir -p "$DIR/bin"
    cd "$DIR"
    "$(brew --prefix lld)/bin/ld64.lld" "${args[@]}" -syslibroot "$(xcrun --show-sdk-path)" \
        "-L$(brew --prefix llvm)/lib" "-L$(brew --prefix lld)/lib" -o bin/baf
}

[[ $# -eq 2 && ("$1" == compile || "$1" == link) ]] || {
    sed -n '2,/^set /p' "${BASH_SOURCE[0]}" | sed '$d; s/^# \{0,1\}//' >&2
    exit 2
}
mkdir -p "$2"
DIR="$(cd "$2" && pwd)"
"$1"
