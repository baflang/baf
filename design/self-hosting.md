# Self-hosting

Baf's compiler and runtime are written in Baf. This document records the
design.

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

**Bootstrap.** An older Baf compiler, the seed, builds Baf. Until a release
that is written in Baf exists, the seed is the last commit with the C++
compiler, whose hash is in [build.sh](../compiler/build.sh), so that commit
must stay in the repository's history. The seed compiles the compiler with the
standard library of its own commit, and the result compiles it again with the
current one. So the compiler can only use what the seed's language and standard
library have, but the standard library can use anything new right away.
Compiling the compiler with itself once more gives the same bytes.

**Releases** link LLVM, LLD and musl statically (`build.sh --static`) and
contain only the native target.

**Tests** that need the compiler run it as another process, since a program
that links LLVM cannot start tasks. `baf test` runs packages in parallel by
starting itself for each.

## Testing for another architecture

`BAF_TARGET=aarch64-unknown-linux-gnu baf test std/task` builds for AArch64 and
runs the result through qemu's user-mode emulation, if the kernel has it
registered (binfmt_misc). Release builds of the compiler contain only the
native target.
