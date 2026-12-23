FROM alpine:3.25

# Alpine has static libraries of LLVM, but not of LLD.
RUN apk add --no-cache \
    bash build-base clang23 cmake curl curl-dev git libxml2-dev libxml2-static linux-headers \
    llvm23-dev llvm23-gtest llvm23-static samurai tar tomlplusplus-dev xz zlib-dev zlib-static \
    zstd-dev zstd-static

SHELL ["/bin/bash", "-euo", "pipefail", "-c"]

ARG LLVM_VERSION

RUN prefix=/usr/lib/llvm23; \
    installed="$("$prefix/bin/llvm-config" --version)"; \
    if [[ "$installed" != "$LLVM_VERSION" ]]; then \
        echo "Alpine has LLVM $installed; update LLVM_VERSION from $LLVM_VERSION" >&2; \
        exit 1; \
    fi; \
    # LLD refers to every target in these lists, which would link them all into Baf. \
    case "$(uname -m)" in \
        x86_64) target=X86 ;; \
        aarch64) target=AArch64 ;; \
    esac; \
    sed -i -E "/^LLVM_[A-Z_]+\\(/{/\\($target\\)/!d}" "$prefix"/include/llvm/Config/*.def; \
    grep -q "^LLVM_TARGET($target)" "$prefix/include/llvm/Config/Targets.def"; \
    mkdir /tmp/llvm; \
    curl -fsSL "https://github.com/llvm/llvm-project/archive/refs/tags/llvmorg-${LLVM_VERSION}.tar.gz" \
        | tar -xz -C /tmp/llvm --strip-components=1 --wildcards \
            '*/cmake/*' '*/libunwind/include/*' '*/lld/*'; \
    cmake -G Ninja -S /tmp/llvm/lld -B /tmp/llvm/build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DLLVM_DIR="$prefix/lib/cmake/llvm" \
        -DBUILD_SHARED_LIBS=OFF \
        -DLLD_BUILD_TOOLS=OFF \
        -DLLVM_INCLUDE_TESTS=OFF; \
    cmake --build /tmp/llvm/build --parallel; \
    cmake --install /tmp/llvm/build; \
    rm -rf /tmp/llvm
