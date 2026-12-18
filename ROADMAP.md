# Roadmap

## Standard library

### P1 — Everyday programs (done)

All P1 packages are complete: `encoding/base64`, `encoding/csv`, `encoding/hex`, `encoding/toml`, `encoding/utf8`, `flag`, `io/fs`, `log`, `maps`, `math/rand`, `net/url`, `os/env`, `os/signal`, `path/filepath`, `regexp`, and `unicode`.

### P2 — Applications and services

Done: `crypto/sha256`, `crypto/sha512`, `encoding/pem`, and `hash`.

- [ ] `archive/tar` — Stream TAR archives for backups and packaging.
- [ ] `archive/zip` — Read and write ZIP archives.
- [ ] `compress/flate` — Streaming DEFLATE for gzip and ZIP.
- [ ] `compress/gzip` — Streaming gzip readers and writers for files and HTTP bodies.
- [ ] `crypto/hmac` — Keyed message authentication over cryptographic hashes.
- [ ] `crypto/x509` — Parse certificates and verify certificate chains against trust stores.
- [ ] `database/sql` — Driver interfaces, connection pooling, parameterized queries, and transactions.
- [ ] `hash/crc32` — CRC-32 checksums for archives and binary formats.
- [ ] `html/template` — HTML rendering with context-aware escaping.
- [ ] `mime` — Parse and format media types and parameters.
- [ ] `mime/multipart` — Stream multipart messages and HTTP file uploads.
- [ ] `net/http/httptest` — Record handler responses and run local test servers.
- [ ] `net/tls` — TLS 1.3 client and server connections with certificate verification and task-aware I/O. See [ROAD_TO_TLS.md](ROAD_TO_TLS.md) for the crypto, ASN.1, and X.509 milestones.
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

## Runtime in Baf

`runtime/` will be replaced with Baf on top of `unsafe`, `atomic`, `sys`, `std/hint`, and `runtime fn`. Runtime-mode functions are done: the compiler enforces no allocation, write barriers, GC frames, safepoints, or calls to non-runtime functions, supports `extern runtime fn`, compiles `std/runtime` into every program (optimized even in debug builds), and lets `extern fn` definitions there export C-ABI symbols. [Rules](SPEC.md) · [Checks](compiler/src/sema/typechecker_runtime_mode.cpp) · [Hints](std/hint/hint.baf)

Done:
- **Comparison and pointer equality.** `baf_rt_memcmp`, `baf_rt_compare_strings`, and `baf_rt_ptr_eq`. [runtime.baf](std/runtime/runtime.baf)
- **Check panics.** Bounds, slice bounds, nil interface, nil pointer, divide-by-zero, and negative-shift panics with source locations. [panic.baf](std/runtime/panic.baf)
- **String switches.** `baf_str_switch_short` and `baf_str_switch_long`. [switch.baf](std/runtime/switch.baf)
- **Interface method table lookups.** `baf_rt_itab_find`. [iface.baf](std/runtime/iface.baf)
- **Test hooks.** `baf_rt_test_begin`, `baf_rt_test_end`, and `baf_rt_test_summary`. [testing.baf](std/runtime/testing.baf)
- **Maps.** Compiler-specialized generic Baf maps. Small (~4-entry) maps are slower than the old C++ implementation, which stored small tables inline. [map.baf](std/runtime/map.baf)
- **Sockets.** Socket calls and descriptor lifecycle in `std/net` over `sys`; the netpoller stays in C++ behind `baf_netpoll_*`. [socket.linux.baf](std/net/socket.linux.baf)

Port one remaining group at a time, deleting its C++ implementation once e2e tests and benchmarks pass. After the last port, remove the inline fast-path list and the C++ 2-field struct argument adapter. [Runtime link step](compiler/src/codegen/llvm_codegen.cpp) · [Runtime C API](runtime/include/baf_runtime.h)

### Prerequisites: machine-level operations

- [ ] **Threads and contexts.** Intrinsics for thread pointer access, task context switching, and thread creation, plus naked functions or module-level assembly. [sys.cpp](runtime/src/sys.cpp) · [signal.cpp](runtime/src/signal.cpp)
- [ ] **SIMD vector types.** Needed for byte search and JSON scanning.

### Possible now

- [ ] **String and slice helpers.** Port memory copy/move/set, trailing-zero count, string concat, `str`/`[]u8` conversions, slice growth, interface equality, and `baf_rt_uncomparable_panic`. Keep SIMD byte-search paths in C++ until vector types land, and keep weak `memcpy`/`memmove`/`memset`/`memcmp` stubs for LLVM-generated calls until replaced. [slice.cpp](runtime/src/slice.cpp) · [mem.cpp](runtime/src/mem.cpp) · [mem_stubs.cpp](runtime/src/mem_stubs.cpp)
- [ ] **Formatting and remaining panics.** Port `printf`, `sprintf`, `baf_rt_fmt_args_from_any`, `baf_rt_write_stdout`, float formatting, `baf_rt_panic_str`, and `baf_rt_panic_arg`. [io.cpp](runtime/src/io.cpp) · [format_float.cpp](runtime/src/format_float.cpp)
- [ ] **Process startup, time, and spawning.** Port argv/env access, vDSO clock lookup, wall-clock/sleep helpers, and `baf_os_spawn` (which must not allocate or pause between `clone` and `execve`). [os.cpp](runtime/src/os.cpp) · [time.cpp](runtime/src/time.cpp)

### After machine-level operations

- [ ] **JSON scanning.** Port `baf_json_scan_string` once SIMD vector types land. [json.cpp](runtime/src/json.cpp)
- [ ] **Signals.** Port signal subscription and the `baf_signal_restorer` assembly trampoline. [signal.cpp](runtime/src/signal.cpp)
- [ ] **Scheduler, netpoller, and OS slab allocator.** Port task creation, parking, timers, cancellation, netpoller, shared threading hooks, and `baf_os_alloc`/`baf_os_free`. [tasks.cpp](runtime/src/tasks.cpp) · [thread_state.cpp](runtime/src/thread_state.cpp) · [alloc.cpp](runtime/src/alloc.cpp)
- [ ] **Garbage collector.** Port allocation, spans, marking, and sweeping last, with `BAF_GC_VERIFY` coverage throughout. [GC design](design/gc.md)

## Language features

Done: fixed-length arrays, user-defined variadic functions, type switches (`switch type`), context-typed struct literals with required field names, and `@source.TrackCaller{}`.

- [ ] **Array follow-ups.** `[...]T{}` literals, `==` and map keys, generics over the length, and arrays of `str`, pointers, and other GC references.
- [ ] **Typed channels.** Buffered and unbuffered task communication, close semantics, and cancellation-aware parking on the scheduler.
- [ ] **Channel selection.** `select` (or equivalent) across multiple channel operations, with cancellation, deadlines, and multiple ready cases.
- [ ] **Tagged unions.** Closed sets of variants with typed payloads and exhaustive `switch`.
- [ ] **Primitive-backed unions.** Simple enums with exhaustive `switch`.

## Compiler

- [ ] **Growable task stacks.** Replace the fixed 128 KiB task stacks (with 4 KiB guard page) so deep recursion does not crash with `SIGSEGV`. [tasks.cpp](runtime/src/tasks.cpp)
- [ ] **Debug information.** Emit DWARF from LLVM codegen for source locations and local variables in debuggers.
