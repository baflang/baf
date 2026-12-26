# Self-hosting

Baf's compiler and runtime are written in Baf. This document records the
design.

## Goals

- No C or C++ files in the repository.
- `baf test` runs every test.
- No feature is dropped: single static release binary, both build profiles,
  x86-64 and AArch64, debug info, segmented stacks, the GC, SIMD crypto.

## Design

**Backend.** Everything from the source to the executable is Baf code. The
type-checked program becomes an IR in SSA form
([compiler/ir](../compiler/ir)), whose text form is a subset of LLVM's.
[compiler/opt](../compiler/opt) optimizes it: inlining, scalar replacement,
value numbering with facts from branches, removal of loads and stores, loop
rotation, hoisting, unrolling, and vectorization of simple loops.
[compiler/backend](../compiler/backend) selects instructions for x86-64 or
AArch64, allocates registers by live ranges that it splits by regions, and
writes ELF objects with DWARF debug info. [compiler/linker](../compiler/linker)
links them, also with C libraries, statically or dynamically. Up to release
0.0.26, the compiler used LLVM and LLD for this.

**C libraries.** `extern "sqlite3" fn` declares a function of a library. A
program that reaches such a function is linked against libc and starts at the C
`main`; every other program, the compiler included, stays freestanding and
static. libc cannot know threads it did not create, so such a program cannot
start tasks (a compile-time error).

**Runtime.** `std/runtime` holds all of the runtime. Its non-generic part is
compiled once into an object archive plus IR for the inlined fast paths,
keyed by a hash of its sources and the compiler, and shipped next to `std`.

**Low-level language features** (reserved for `std` where noted):
C function pointer types, `asm fn`, addresses of locals in `runtime fn`,
vector intrinsics, target-feature and no-split-stack attributes.

**Bootstrap.** An older Baf compiler, the seed, builds Baf. It is a release,
whose version and checksums are in [build.sh](../compiler/build.sh), which
downloads it once. The seed compiles the compiler with the standard library of
its own release, and the result compiles it again with the current one. So the
compiler can only use what the seed's language and standard library have, but
the standard library can use anything new right away. To use something newer in
the compiler, release it first and then make that release the seed. Compiling
the compiler with itself once more gives the same bytes. Release 0.0.6, the
first one written in Baf, was built from the last compiler written in C++,
commit 5b011dd.

**Releases** are the compiler, which is one static executable that can build for
every target, and the standard library.

**Tests** that need the compiler run it as another process. `baf test` runs packages in parallel by
starting itself for each.

## Testing for another architecture

`BAF_TARGET=aarch64-unknown-linux-gnu baf test std/task` builds for AArch64 and
runs the result through qemu's user-mode emulation, if the kernel has it
registered (binfmt_misc).
