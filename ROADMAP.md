# Roadmap

## Standard library

### P1 — Everyday programs

- [x] `encoding/base64` — Standard and URL-safe Base64 with padded and unpadded variants.
- [ ] `encoding/csv` — Streaming CSV readers and writers.
- [x] `encoding/hex` — Hexadecimal encoding and decoding of bytes.
- [ ] `encoding/toml` — Read and write TOML configuration files.
- [x] `encoding/utf8` — Validate, encode, and decode UTF-8 and iterate over code points.
- [ ] `flag` — Typed command-line flags, argument parsing, and usage text.
- [ ] `io/fs` — Read-only filesystem interfaces for opening, listing, and walking files on disk or in memory.
- [ ] `log` — Structured logging with levels, fields, and text and JSON output.
- [ ] `maps` — Generic helpers for cloning and merging maps and collecting keys and values.
- [ ] `math/rand` — Seedable pseudorandom generators and shuffling for tests and simulations.
- [x] `net/url` — URL parsing, percent escaping for path segments and query parameters, and repeated query values.
- [ ] `os/signal` — Handle process signals such as `SIGINT` and `SIGTERM` for graceful shutdown.
- [ ] `path/filepath` — OS-aware path joining, cleaning, relative paths, and globbing.
- [ ] `regexp` — Regular expression matching, capture groups, splitting, and replacement.
- [ ] `unicode` — Unicode character properties and case mapping.

### P2 — Applications and services

- [ ] `archive/tar` — Stream TAR archives for backups and packaging.
- [ ] `archive/zip` — Read and write ZIP archives.
- [ ] `compress/flate` — Streaming DEFLATE for gzip and ZIP.
- [ ] `compress/gzip` — Streaming gzip readers and writers for files and HTTP bodies.
- [ ] `crypto/hmac` — Keyed message authentication over cryptographic hashes.
- [ ] `crypto/sha256` — SHA-256 digests for interoperability and integrity checks.
- [ ] `crypto/x509` — Parse certificates and verify certificate chains against trust stores.
- [ ] `database/sql` — Driver interfaces, connection pooling, parameterized queries, and transactions.
- [ ] `encoding/pem` — Read and write PEM blocks used by certificates and keys.
- [ ] `hash` — Shared interfaces for incremental digests and checksums.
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

`runtime/` will be replaced with Baf. The `unsafe`, `atomic`, and `sys` packages already cover raw memory, atomic operations, and system calls. The two steps below cover the rest, in this order.

### Next: runtime-mode functions

Code inside the allocator, collector, or scheduler cannot use the services it implements. If the allocator allocated, or the scheduler reached a point where its own task could be paused, it would re-enter itself while its state is inconsistent. The compiler currently adds such operations to ordinary Baf code without any sign in the source: an escaping variable allocates, and a `for` loop polls for a pause in programs that use tasks. Runtime-mode functions make the compiler guarantee that none of this happens.

- [ ] **Annotation.** Mark a function as runtime-mode. The exact syntax is undecided. Only the standard library may use it.
- [ ] **Checks.** Reject a runtime-mode function that allocates, stores a traced reference in the heap (which needs a write barrier), or calls a function that is not runtime-mode. The error names the operation, and the call that leads to it. Cover implicit allocations: escaping variables, closures, interface conversions, string concatenation, `append`, and maps. Panics stay allowed, because they print a message and exit without allocating.
- [ ] **Code generation.** Emit no GC frame and no safepoint poll in these functions, including in their loops. Keep this true when they are inlined into ordinary functions.
- [ ] **External functions.** Allow the annotation on `extern fn`, as a promise that the C++ implementation follows the same rules. This replaces the list of function names in the compiler. [Current list](compiler/src/codegen/llvm_gc_analysis.cpp)
- [ ] **Exported symbols.** Let a standard library function define a `baf_*` symbol that compiler-generated code and the remaining C++ can call. This includes ordinary functions, since helpers such as string concatenation need to allocate. Today a Baf function can call such symbols but cannot define one. Compile the packages that define them into every program that needs them, without an `import`.
- [ ] **Static globals.** Guarantee that globals used by runtime-mode functions have constant initial values and hold no traced references, so they are valid before package initializers run.

This step is finished when:

- Compiler tests cover every rejected operation, and inspect the generated code for frames, polls, and barriers in debug and optimized builds.
- `baf_rt_memcmp`, which both compiler-generated code and the remaining C++ call, is written in Baf, and its C++ version is deleted without a slowdown.
- The end-to-end tests pass, including with `BAF_GC_VERIFY`.

### Then: machine-level operations

- [ ] **Threads and contexts.** Add intrinsics to read and set the thread pointer, switch task contexts, and create threads. Add naked functions or module-level assembly. [Current assembly](runtime/src/sys.cpp)
- [ ] **Code generation hints.** Let Baf code mark a function as cold or never inlined, mark a branch as unlikely, and select the `preserve_most` calling convention that write barriers use. These replace the rule that never inlines `sync` functions whose names end in `_slow`. [Current rule](compiler/src/codegen/llvm_declarations.cpp)
- [ ] **SIMD vector types.** Needed by the byte search and other vectorized helpers.

## Runtime in Baf

Port one group of `baf_*` functions at a time. Each port deletes the C++ implementation, and passes the end-to-end tests and the relevant benchmarks before and after. Once the last port lands, remove the list of runtime functions to inline and the adapter for C++ struct arguments. [Runtime link step](compiler/src/codegen/llvm_codegen.cpp) · [Runtime C API](runtime/include/baf_runtime.h)

Possible now:

- [ ] **Maps.** Replace the type-erased table with a generic Baf implementation specialized per key and value type, and have the compiler lower map syntax to it. Built on ordinary slices, it gets tracing and write barriers from the compiler. Compare the `hashmap` and `hashmap_churn` benchmarks, since bounds checks may cost more than the specialization saves. [Current maps](runtime/src/map.cpp)
- [ ] **Sockets.** Move the socket calls in `net.cpp` to `std/net` on top of `sys`. The netpoller stays in C++ and is called through a few `extern` functions, as `sync` does for parking. [Current sockets](runtime/src/net.cpp)

After runtime-mode functions:

- [ ] **String and slice helpers.** Port memory copying and comparison, string concatenation, conversion between strings and bytes, slice growth, and interface equality from `slice.cpp` and `mem.cpp`. Keep the SIMD paths in C++ until vector types land.
- [ ] **Formatting and test hooks.** Port `printf`, `sprintf`, float formatting, panic messages, and the functions behind `baf test`. [Current formatting](runtime/src/io.cpp)
- [ ] **Process startup and spawning.** Port argument and environment access, the vDSO clock lookup, and `baf_os_spawn`. The child of a spawn runs between `clone` and `execve`, where it must not allocate or pause. [Current code](runtime/src/os.cpp)

After machine-level operations:

- [ ] **JSON scanning.** Port the string scanner, which needs SIMD vectors to keep its speed, and the key comparison. [Current scanner](runtime/src/json.cpp)
- [ ] **Scheduler and netpoller.** Port task creation, parking, timers, cancellation, and the netpoller. [Current scheduler](runtime/src/tasks.cpp)
- [ ] **Garbage collector.** Port allocation, spans, marking, and sweeping last, with `BAF_GC_VERIFY` coverage throughout. [GC design](design/gc.md)

## Language features

- [ ] **Typed channels.** Support buffered and unbuffered communication between tasks, define close semantics, and park blocked senders and receivers on the task scheduler so they can respond to scope cancellation.
- [ ] **Channel selection.** Add `select` or an equivalent mechanism for waiting on multiple channel operations. Define how it handles cancellation, deadlines, and multiple ready cases.
- [ ] **User-defined variadic functions.** Allow ordinary functions to accept a variable number of typed arguments and forward a slice as variadic arguments.
- [ ] **Tagged unions.** Explore types with a closed set of variants, typed payloads, and exhaustive `switch` handling.
- [ ] **Primitive-backed unions.** Explore simple enums with exhaustive `switch` handling.

## Compiler

- [ ] **Growable task stacks.** Replace the fixed 128 KiB task stacks so deep recursion can continue past the current limit without hitting the 4 KiB guard page and crashing with `SIGSEGV`. [Current stack allocation](runtime/src/tasks.cpp)
- [ ] **Debug information.** Emit DWARF from LLVM codegen so debuggers can show Baf source locations and local variables.
