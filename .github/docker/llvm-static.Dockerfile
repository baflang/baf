FROM alpine:3.25

RUN apk add --no-cache \
    bash build-base git cmake samurai clang23 python3 tomlplusplus-dev linux-headers curl tar xz

SHELL ["/bin/bash", "-euo", "pipefail", "-c"]

ARG LLVM_VERSION
ARG LLVM_TARGET

RUN mkdir -p /tmp/llvm-src /tmp/llvm-build; \
    curl -fsSL "https://github.com/llvm/llvm-project/archive/refs/tags/llvmorg-${LLVM_VERSION}.tar.gz" \
        | tar -xz -C /tmp/llvm-src --strip-components=1; \
    cmake -G Ninja -S /tmp/llvm-src/llvm -B /tmp/llvm-build \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/opt/llvm-static \
        -DLLVM_ENABLE_PROJECTS="lld" \
        -DLLVM_TARGETS_TO_BUILD="${LLVM_TARGET}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DLLVM_BUILD_LLVM_DYLIB=OFF \
        -DLLVM_LINK_LLVM_DYLIB=OFF \
        -DLLVM_ENABLE_ZLIB=OFF \
        -DLLVM_ENABLE_ZSTD=OFF \
        -DLLVM_ENABLE_LIBXML2=OFF \
        -DLLVM_ENABLE_LIBEDIT=OFF \
        -DLLVM_ENABLE_CURL=OFF \
        -DLLVM_ENABLE_HTTPLIB=OFF \
        -DLLVM_INCLUDE_TESTS=OFF \
        -DLLVM_INCLUDE_UTILS=OFF \
        -DLLVM_INCLUDE_EXAMPLES=OFF \
        -DLLVM_INCLUDE_BENCHMARKS=OFF \
        -DLLVM_INCLUDE_DOCS=OFF \
        -DLLVM_ENABLE_OCAMLDOC=OFF \
        -DLLVM_ENABLE_BINDINGS=OFF \
        -DLLVM_TOOL_LLVM_EXEGESIS_BUILD=OFF \
        -DLLVM_TOOL_LLVM_MCA_BUILD=OFF \
        -DLLVM_TOOL_LLI_BUILD=OFF \
        -DLLVM_TOOL_OPT_BUILD=OFF \
        -DLLVM_TOOL_LLC_BUILD=OFF \
        -DLLVM_TOOL_LLVM_LTO_BUILD=OFF \
        -DLLVM_TOOL_LLVM_LTO2_BUILD=OFF \
        -DLLVM_TOOL_LTO_BUILD=OFF \
        -DLLVM_TOOL_LLVM_DWARFDUMP_BUILD=OFF \
        -DLLVM_TOOL_LLVM_OBJDUMP_BUILD=OFF \
        -DLLVM_TOOL_LLVM_READOBJ_BUILD=OFF \
        -DLLVM_TOOL_DSYMUTIL_BUILD=OFF \
        -DLLVM_TOOL_LLVM_JITLINK_BUILD=OFF \
        -DLLVM_TOOL_LLVM_RTDYLD_BUILD=OFF; \
    cmake --build /tmp/llvm-build --parallel; \
    cmake --install /tmp/llvm-build; \
    rm -rf /tmp/llvm-src /tmp/llvm-build
