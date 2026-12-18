# Roadmap

## Standard library

### P1 — Everyday programs

- [x] `encoding/base64` — Standard and URL-safe Base64 with padded and unpadded variants.
- [x] `encoding/csv` — Streaming CSV readers and writers.
- [x] `encoding/hex` — Hexadecimal encoding and decoding of bytes.
- [x] `encoding/toml` — Read and write TOML configuration files.
- [x] `encoding/utf8` — Validate, encode, and decode UTF-8 and iterate over code points.
- [x] `flag` — Typed command-line flags, argument parsing, and usage text.
- [x] `io/fs` — Read-only filesystem interfaces for opening, listing, and walking files on disk or in memory.
- [x] `log` — Structured logging with levels, fields, and text and JSON output.
- [x] `maps` — Generic helpers for cloning, merging, comparing, and filtering maps and collecting keys and values.
- [x] `math/rand` — Seeded pseudorandom generators and shuffling for tests, simulations, and benchmarks. `crypto/rand` has the same helpers without a seed.
- [x] `net/url` — URL parsing, percent escaping for path segments and query parameters, and repeated query values.
- [x] `os/env` — Load typed configuration from environment variables into annotated structs.
- [x] `os/signal` — Handle process signals such as `SIGINT` and `SIGTERM` for graceful shutdown.
- [x] `path/filepath` — OS-aware path joining, cleaning, relative paths, matching, globbing, and directory walks.
- [x] `regexp` — Regular expression matching, capture groups, splitting, and replacement.
- [x] `unicode` — Unicode character properties and case mapping.

### P2 — Applications and services

- [ ] `archive/tar` — Stream TAR archives for backups and packaging.
- [ ] `archive/zip` — Read and write ZIP archives.
- [ ] `compress/flate` — Streaming DEFLATE for gzip and ZIP.
- [ ] `compress/gzip` — Streaming gzip readers and writers for files and HTTP bodies.
- [ ] `crypto/hmac` — Keyed message authentication over cryptographic hashes.
- [x] `crypto/sha256` — SHA-256 digests for interoperability and integrity checks.
- [x] `crypto/sha512` — SHA-384 and SHA-512 digests.
- [ ] `crypto/x509` — Parse certificates and verify certificate chains against trust stores.
- [ ] `database/sql` — Driver interfaces, connection pooling, parameterized queries, and transactions.
- [x] `encoding/pem` — Read and write PEM blocks used by certificates and keys.
- [x] `hash` — Shared interfaces for incremental digests and checksums.
- [ ] `hash/crc32` — CRC-32 checksums for archives and binary formats.
- [ ] `html/template` — HTML rendering with context-aware escaping.
- [ ] `mime` — Parse and format media types and parameters.
- [ ] `mime/multipart` — Stream multipart messages and HTTP file uploads.
- [ ] `net/http/httptest` — Record handler responses and run local test servers.
- [ ] `net/tls` — TLS client and server connections with certificate verification and task-aware I/O.
- [ ] `text/template` — Render plain-text templates with substitutions, conditions, and loops.

### P3 — Additional formats and data structures

- [ ] `compress/zlib` — Read and write zlib streams on top of DEFLATE.
- [ ] `container/deque` — Generic double-ended queues.
- [ ] `container/heap` — Generic priority queues.
- [ ] `encoding/xml` — Streaming XML parsing and typed encoding and decoding.
- [ ] `math/big` — Arbitrary-precision integers and rationals.
- [ ] `net/netip` — Value types for IPv4 and IPv6 addresses, address-port pairs, and CIDR prefixes.

### Networking gaps in existing packages

- [ ] Extend `net.lookup_ip` to resolve IPv4 and IPv6 addresses via DNS with task cancellation and deadlines. [Current resolver](std/net/resolve.baf)
- [ ] Restore the `net/http` client with streaming bodies and connection reuse. Add HTTPS once `net/tls` is available.

## Low-level foundations

`runtime/` will be replaced with Baf. The `unsafe`, `atomic`, and `sys` packages already cover raw memory, atomic operations, and system calls. Runtime-mode functions and machine-level operations cover the rest.

### Done: runtime-mode functions

Code inside the allocator, collector, or scheduler cannot use the services it implements. If the allocator allocated, or the scheduler reached a point where its own task could be paused, it would re-enter itself while its state is inconsistent. A `runtime fn` is a function in which the compiler guarantees that none of this happens. [Rules](SPEC.md) · [Checks](compiler/src/sema/typechecker_runtime_mode.cpp)

- [x] **Annotation.** `runtime fn` marks a runtime-mode function. Only the standard library may use it.
- [x] **Checks.** Reject allocations, including implicit ones, stores that need a write barrier, and calls to functions that are not runtime-mode.
- [x] **Code generation.** Emit no GC frame and no safepoint poll, also when the function is inlined into an ordinary one.
- [x] **External functions.** `extern runtime fn` promises that a C++ implementation follows the same rules.
- [x] **Exported symbols.** In `std/runtime`, an `extern fn` with a body defines a `baf_*` symbol for compiler-generated code and the remaining C++. The package is compiled into every program, and optimized in debug builds too. [Package](std/runtime/runtime.baf)
- [x] **Static globals.** Globals used by runtime-mode functions hold no traced references. Their initial values are compile-time constants, like those of all globals.

### Next: machine-level operations

- [ ] **Threads and contexts.** Add intrinsics to read and set the thread pointer, switch task contexts, and create threads. Add naked functions or module-level assembly. [Current assembly](runtime/src/sys.cpp)
- [x] **Code generation hints.** `std/hint` provides `@hint.Cold{}`, `@hint.NoInline{}` and `@hint.PreserveMost{}` for functions, and `hint.likely` and `hint.unlikely` for branch conditions. The slow paths of `sync` use `@hint.Cold{}` in place of the rule that never inlined functions whose names end in `_slow`. [Hints](std/hint/hint.baf)
- [ ] **SIMD vector types.** Needed by the byte search and other vectorized helpers.

## Runtime in Baf

Port one group of `baf_*` functions at a time. Each port deletes the C++ implementation, and passes the end-to-end tests and the relevant benchmarks before and after. Once the last port lands, remove the list of runtime functions to inline and the adapter for C++ struct arguments. [Runtime link step](compiler/src/codegen/llvm_codegen.cpp) · [Runtime C API](runtime/include/baf_runtime.h)

Done:

- [x] **Comparison.** `baf_rt_memcmp` and string ordering. [Package](std/runtime/runtime.baf)
- [x] **Maps.** The compiler specializes a generic Baf map for each key and value type and lowers map syntax to it. Building maps of about four entries is slower than in C++, which stored small tables inside the map object. [Maps](std/runtime/map.baf)
- [x] **Sockets.** The socket calls and the descriptor lifecycle are in `std/net` on top of `sys`. The netpoller stays in C++ behind a few `baf_netpoll_*` functions. [Sockets](std/net/socket.linux.baf)

Possible now:

- [ ] **String and slice helpers.** Port memory copying, string concatenation, conversion between strings and bytes, slice growth, and interface equality from `slice.cpp` and `mem.cpp`. Keep the SIMD paths in C++ until vector types land.
- [ ] **Formatting.** Port `printf`, `sprintf`, float formatting and panic messages. The functions behind `baf test` are already in `std/runtime`. [Current formatting](runtime/src/io.cpp)
- [ ] **Process startup and spawning.** Port argument and environment access, the vDSO clock lookup, and `baf_os_spawn`. The child of a spawn runs between `clone` and `execve`, where it must not allocate or pause. [Current code](runtime/src/os.cpp)

After machine-level operations:

- [ ] **JSON scanning.** Port the string scanner, which needs SIMD vectors to keep its speed, and the key comparison. [Current scanner](runtime/src/json.cpp)
- [ ] **Scheduler and netpoller.** Port task creation, parking, timers, cancellation, and the netpoller. [Current scheduler](runtime/src/tasks.cpp)
- [ ] **Garbage collector.** Port allocation, spans, marking, and sweeping last, with `BAF_GC_VERIFY` coverage throughout. [GC design](design/gc.md)

## Language features

- [x] **Array types.** Support for `var x [8]u8` types.
- [ ] **Array follow-ups.** `[...]T{}` literals, `==` and map keys, generics over the length, and arrays of `str`, pointers and other GC references.
- [ ] **Typed channels.** Support buffered and unbuffered communication between tasks, define close semantics, and park blocked senders and receivers on the task scheduler so they can respond to scope cancellation.
- [ ] **Channel selection.** Add `select` or an equivalent mechanism for waiting on multiple channel operations. Define how it handles cancellation, deadlines, and multiple ready cases.
- [x] **User-defined variadic functions.** Allow ordinary functions to accept a variable number of typed arguments and forward a slice as variadic arguments.
- [ ] **Tagged unions.** Explore types with a closed set of variants, typed payloads, and exhaustive `switch` handling.
- [ ] **Primitive-backed unions.** Explore simple enums with exhaustive `switch` handling.

## Compiler

- [ ] **Growable task stacks.** Replace the fixed 128 KiB task stacks so deep recursion can continue past the current limit without hitting the 4 KiB guard page and crashing with `SIGSEGV`. [Current stack allocation](runtime/src/tasks.cpp)
- [ ] **Debug information.** Emit DWARF from LLVM codegen so debuggers can show Baf source locations and local variables.
