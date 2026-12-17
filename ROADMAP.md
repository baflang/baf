# Roadmap

## Standard library

### P1 — Everyday programs

- [ ] `encoding/base64` — Standard and URL-safe Base64 for binary data in text.
- [x] `encoding/binary` — Byte-order conversions and variable-length integers for files and protocols.
- [ ] `encoding/csv` — Streaming CSV readers and writers.
- [ ] `encoding/hex` — Hexadecimal encoding and decoding of bytes.
- [ ] `encoding/toml` — Read and write TOML configuration files.
- [ ] `flag` — Typed command-line flags, argument parsing, and usage text.
- [ ] `io/fs` — Read-only filesystem interfaces for opening, listing, and walking files on disk or in memory.
- [ ] `log` — Structured logging with levels, fields, and text and JSON output.
- [ ] `maps` — Generic helpers for cloning and merging maps and collecting keys and values.
- [ ] `math/rand` — Seedable pseudorandom generators and shuffling for tests and simulations.
- [ ] `os/signal` — Handle process signals such as `SIGINT` and `SIGTERM` for graceful shutdown.
- [ ] `path/filepath` — OS-aware path joining, cleaning, relative paths, and globbing.
- [ ] `regexp` — Regular expression matching, capture groups, splitting, and replacement.
- [ ] `unicode` — Unicode character properties and case mapping.
- [ ] `unicode/utf8` — Validate, encode, and decode UTF-8 and iterate over code points.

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

These language features let Baf express the code that lives in `runtime/` today. Each one is gated to `unsafe` code or runtime-only packages so ordinary programs keep their safety guarantees. Land them in this order, since each step depends on the ones before it.

- [ ] **Raw memory access.** Add an untraced pointer type with typed loads and stores, pointer arithmetic, conversion to and from `u64`, `sizeof` and `alignof`, and C-layout and packed struct attributes. Today `*T` is always traced by the GC and an address from `sys.str_data_addr` cannot be dereferenced. [Current intrinsics](std/sys/sys.baf)
- [ ] **Atomic intrinsics.** Provide load, store, swap, compare-and-swap, add, and fence with explicit memory orderings, lowered directly to LLVM atomics. This replaces the `baf_sync_atomic_*` runtime calls, which are inlined only in optimized builds. [Current atomics](std/sync/sync.baf)
- [ ] **Runtime-mode functions.** Add an annotation for functions that must not allocate, push a GC frame, poll a safepoint, emit write barriers, or raise allocating panics, and have the compiler reject code that does. Add untraced static globals. A collector, allocator, or scheduler written in Baf needs this so it cannot re-enter itself.
- [ ] **Machine-level escape hatches.** Provide intrinsics to read and set the thread pointer, switch task contexts, and create threads. Add naked functions or module-level assembly, calling-convention attributes such as `preserve_most` for the write barrier, branch-likelihood and cold hints, and SIMD vector types. [Current assembly](runtime/src/sys.cpp)

## Runtime in Baf

Replace `runtime/` with Baf one `baf_*` symbol at a time. Each port keeps the symbol's contract, deletes the C++ implementation, and passes the end-to-end tests and the relevant benchmarks before and after. Runtime code compiled as Baf shares the program's LLVM module, so it is inlined across the boundary in every build profile. That replaces the hand-picked inline list and the struct-argument ABI adapter in codegen. [Runtime link step](compiler/src/codegen/llvm_codegen.cpp) · [Runtime C API](runtime/include/baf_runtime.h)

- [ ] **System call wrappers.** Port the file, process, directory, time, and socket wrappers in `os.cpp`, `io.cpp`, `time.cpp`, and `net.cpp` to `std/sys` syscalls. Requires raw memory access for `stat` structures, directory entries, and socket addresses.
- [ ] **Formatting and test hooks.** Port `printf`, `sprintf`, float formatting, and `testing.cpp`.
- [ ] **String and slice helpers.** Port `ascii_lower`, string comparison, byte search, concatenation, conversion between strings and bytes, and slice growth from `slice.cpp` and `mem.cpp`. Keep SIMD paths in C++ until vector types land.
- [ ] **Maps.** Replace the type-erased table in `map.cpp` with a generic Baf implementation specialized per key and value type, so hashing and equality are no longer byte-wise calls through the runtime. Compare `hashmap` and `hashmap_churn` before and after. Requires runtime-mode functions for barrier-aware stores. [Current maps](runtime/src/map.cpp)
- [ ] **Synchronization.** Port mutex, read-write mutex, and wait group slow paths and the futex parking in `sync.cpp`. Requires atomic intrinsics.
- [ ] **Scheduler and netpoller.** Port task creation, parking, cancellation, and the netpoller in `tasks.cpp`. Requires runtime-mode functions and machine-level escape hatches. [Current scheduler](runtime/src/tasks.cpp)
- [ ] **Garbage collector.** Port allocation, spans, marking, and sweeping last, keeping `BAF_GC_VERIFY` coverage throughout. The marker core can stay in C++ until the scheduler port has proven runtime-mode code. [GC design](design/gc.md)

## Language features

- [ ] **Typed channels.** Support buffered and unbuffered communication between tasks, define close semantics, and park blocked senders and receivers on the task scheduler so they can respond to scope cancellation.
- [ ] **Channel selection.** Add `select` or an equivalent mechanism for waiting on multiple channel operations. Define how it handles cancellation, deadlines, and multiple ready cases.
- [ ] **User-defined variadic functions.** Allow ordinary functions to accept a variable number of typed arguments and forward a slice as variadic arguments.
- [ ] **Tagged unions.** Explore types with a closed set of variants, typed payloads, and exhaustive `switch` handling.
- [ ] **Primitive-backed unions.** Explore simple enums with exhaustive `switch` handling.

## Compiler and runtime

- [ ] **Scalable garbage collection.** Large heaps are marked concurrently and swept lazily. Next, pace collection by memory footprint and sweep in the background. Introduce young collections when measurements show a reduction in total GC work. [GC design](design/gc.md)
- [ ] **Growable task stacks.** Replace the fixed 128 KiB task stacks so deep recursion can continue past the current limit without hitting the 4 KiB guard page and crashing with `SIGSEGV`. [Current stack allocation](runtime/src/tasks.cpp)
- [ ] **Debug information.** Emit DWARF from LLVM codegen so debuggers can show Baf source locations and local variables.
