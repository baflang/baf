# Self-hosting

Baf's compiler and runtime are written in Baf. This document records the
design and, until the port is finished, its progress.

## Goals

- No C or C++ files in the repository.
- `baf test` runs every test.
- No feature is dropped: single static release binary, both build profiles,
  x86-64 and AArch64, debug info, segmented stacks, the GC, SIMD crypto.

## Design

**LLVM and LLD.** The compiler calls LLVM's C API (and LLD's
`lld::elf::link`, by its mangled name) through a C FFI:
`extern "LLVM" fn LLVMContextCreate() *Context`. The string names the library.
A program that reaches such a function is linked against libc and starts at
the C `main`; every other program stays freestanding and static. libc cannot
know threads it did not create, so such a program cannot start tasks (a
compile-time error).

**Runtime.** `std/runtime` holds all of the runtime. Its non-generic part is
compiled once into an object archive plus bitcode for the inlined fast paths,
keyed by a hash of its sources and the compiler, and shipped next to `std`.

**Low-level language features** (reserved for `std` where noted):
C function pointer types, `asm fn`, addresses of locals in `runtime fn`,
vector intrinsics, target-feature and no-split-stack attributes.

**Bootstrap.** Baf is built by an earlier Baf. Until a self-hosted release
exists, the seed is built from the last C++ commit in the history.

## Order of work

1. [x] C++ compiler: add the features above (this commit becomes the seed)
2. [x] Port `runtime/` to `std/runtime`, comparing benchmarks
3. [ ] Port `compiler/` to Baf, comparing `--emit-ir` with the C++ compiler
4. [ ] Self-compile to a fixed point (stage 2 == stage 3)
5. [ ] Port unit, error, program and CLI tests to `baf test`
6. [ ] Delete C++ and CMake; bootstrap script, CI, release, docs
7. [ ] Measure compile time, binary size, speed and memory against the baseline

## Testing for another architecture

`BAF_TARGET=aarch64-unknown-linux-gnu baf test std/task` builds for AArch64 and
runs the result through qemu's user-mode emulation, if the kernel has it
registered (binfmt_misc). Release builds of the compiler contain only the
native target.
