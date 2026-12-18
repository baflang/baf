# Roadmap

Prioritized to move Baf from a strong core language into one ready for real CLI tools and network services.

## 1. Reliability and core tooling

- [x] **Growable task stacks.** Task stacks reserve 64 MiB and grow on demand from 64 KiB; running past the limit panics with `stack overflow` instead of crashing with `SIGSEGV`. [tasks.cpp](runtime/src/tasks.cpp)
- [ ] **Consider: segmented task stacks.** Each task stack today is its own 64 MiB reservation, so every parked task costs a 4 KiB stack page, about 4 KiB of page tables, and two kernel memory mappings. In `task_runtime idle` (131,072 parked tasks), Baf takes 1.7 s and 562 MB of RSS plus about 540 MB of page tables, against 0.26 s and 348 MB for Go and 0.06 s and 52 MB for Rust. Linux's common default `vm.max_map_count` of 65,530 caps a process at about 32,000 tasks. Stacks cannot be copied the way Go copies them, because GC frames and stack-allocated values point into them, so the candidate is segmented stacks: a compiler-emitted stack check at function entry (skipped for small leaf functions) that continues on a new segment from a pool when the current one is full. Segments never move, need no guard pages or mappings of their own, and can start at a few KiB. To avoid the hot-split problem that made Go and Rust abandon segmented stacks, keep the most recent segment cached on the task so crossing a boundary again just switches the stack pointer, grow segment sizes geometrically, and free spare segments when a task parks or at GC. Prototype it and decide from `task_runtime` (spawn and idle), `http_sustained` at 10,000 clients, and a call-heavy recursion benchmark for the cost of the stack check. [tasks.cpp](runtime/src/tasks.cpp)
- [x] **Debug information and stack traces.** Binaries carry DWARF: gdb shows Baf functions, lines and local variables, and panics print the stack, inlined calls included, from frame pointers and the program's own line tables. [Design](design/debug-info.md) · [trace.cpp](runtime/src/trace.cpp)
- [x] **Code formatter (`baf fmt`).** Establish a canonical style before more stdlib and user code accumulates.

## 2. API-shaping language features

Land features that affect public API signatures before growing the rest of the standard library.

Done: fixed-length arrays, user-defined variadic functions, type switches (`switch type`), context-typed struct literals with required field names, and `@source.TrackCaller{}`.

- [ ] **Primitive-backed unions.** Simple enums with exhaustive `switch` handling.
- [ ] **Tagged unions.** Closed sets of variants with typed payloads and exhaustive `switch` handling.
- [ ] **Error wrapping and inspection.** Standardize `errors.is`, `errors.as`, and unwrapping on top of `switch type`, replacing per-package `is_*` helpers. [errors.baf](std/errors/errors.baf)
- [ ] **Array follow-ups.** Prioritize `==`, map keys, and arrays of `str`, pointers, and other GC references; follow with `[...]T{}` literals and generics over the length.
- [ ] **Typed channels and `select` (as needed).** Buffered and unbuffered communication with close semantics, cancellation, and deadlines on the task scheduler once real workloads outgrow `task.Scope` and `sync`.

## 3. Networking and TLS

- [ ] **DNS resolution.** Extend `net.lookup_ip` to resolve IPv4 and IPv6 addresses via DNS with task cancellation and deadlines. [resolve.baf](std/net/resolve.baf)
- [ ] **`net/http` client.** Restore the HTTP/1.1 client with streaming bodies and connection reuse. Add HTTPS once `net/tls` is available.
- [ ] **`net/tls`.** TLS 1.3 client and server connections with certificate verification and task-aware I/O. Ship hybrid key agreement (`X25519MLKEM768`) and classical compatibility without gating initial HTTPS on ML-DSA. See [ROAD_TO_TLS.md](ROAD_TO_TLS.md) for crypto, ASN.1, and X.509 milestones.
- [x] **`crypto/hmac` and `hash/crc32`.** Incremental and one-shot HMAC with constant-time MAC comparison, plus IEEE, Castagnoli, and Koopman CRC-32. [HMAC](std/crypto/hmac) · [CRC-32](std/hash/crc32)
- [x] **Cryptographic foundations.** `crypto/hkdf` for key derivation, `crypto/subtle` for constant-time operations, and `crypto/sha3` for SHA-3 and streaming SHAKE. The first milestone in [ROAD_TO_TLS.md](ROAD_TO_TLS.md) is complete.
- [x] **`crypto/x509` (parsing and identity).** DER and PEM certificates, public key metadata, certificate pools, and DNS/IP subject alternative name matching. [Package](std/crypto/x509)
- [x] **`net/http/httptest` (HTTP).** Synthetic requests, response recorders, and task-scoped loopback HTTP servers. [Package](std/net/http/httptest)
- [ ] **TLS support follow-ups.** X.509 key decoding, certificate chain verification, system trust stores, and HTTPS test servers. See [ROAD_TO_TLS.md](ROAD_TO_TLS.md).
- [x] **P1: `compress/flate`.** Streaming raw DEFLATE encoding and decoding, stored and Huffman-coded blocks, compression levels 0–9, preset dictionaries, flush and reusable state. Verified against zlib and benchmarked for HTTP and incompressible data. Foundation for gzip, zlib, and ZIP. [Package](std/compress/flate)
- [x] **P1: `compress/gzip`.** Streaming gzip encoding and decoding over DEFLATE, CRC-32 and uncompressed size validation, metadata headers, concatenated members, flush, and reusable state. Verified against Python gzip and zlib. [Package](std/compress/gzip)
- [ ] **HTTP content negotiation.** Select a supported coding using `Accept-Encoding` preferences, emit `Content-Encoding` and `Vary: Accept-Encoding`, and support streaming compression and decompression. Start with gzip, then prefer Zstandard for dynamic responses and Brotli for precompressed static assets when accepted.
- [ ] **P2: `compress/zstd`.** Streaming Zstandard for fast general-purpose compression, dynamic HTTP responses, and archives. Supported by current Chromium, Firefox, and Safari.
- [ ] **P2: `compress/zlib`.** Read and write zlib streams over DEFLATE with Adler-32 validation for HTTP deflate, PNG, and other formats.
- [ ] **P3: `compress/brotli`.** Streaming Brotli for high-ratio compression of web content and precompressed static assets.

## 4. Tooling and dependency hygiene

- [ ] **Lockfile and dependency resolution.** Add `baf.lock` with pinned commits and checksums, plus diamond-dependency resolution in [project.cpp](compiler/src/driver/project.cpp).
- [ ] **Package-level incremental compilation.** Reuse unchanged package objects instead of invalidating the whole `program.o` on any edit. [build_cache.cpp](compiler/src/driver/build_cache.cpp)
- [ ] **Compiler-backed LSP.** Replace the JS source index in [vscode-extension](vscode-extension/README.md) so hover, go-to-definition, and rename handle inferred types, comptime reflection, and implicit interfaces accurately.

## 5. Later and opportunistic

### Remaining standard library

Done — **Earlier P1 packages:** `encoding/base64`, `encoding/csv`, `encoding/hex`, `encoding/toml`, `encoding/utf8`, `flag`, `io/fs`, `log`, `maps`, `math/rand`, `net/url`, `os/env`, `os/signal`, `path/filepath`, `regexp`, and `unicode`. **Earlier P2 packages:** `crypto/hkdf`, `crypto/hmac`, `crypto/sha256`, `crypto/sha3`, `crypto/sha512`, `crypto/subtle`, `encoding/pem`, `hash`, and `hash/crc32`.

- [ ] `archive/tar` — Stream TAR archives for backups and packaging.
- [ ] `archive/zip` — Read and write ZIP archives.
- [ ] `container/deque` — Generic double-ended queues.
- [ ] `container/heap` — Generic priority queues.
- [ ] `database/sql` — Driver interfaces, connection pooling, parameterized queries, and transactions.
- [ ] `encoding/xml` — Streaming XML parsing and typed encoding and decoding.
- [ ] `html/template` — HTML rendering with context-aware escaping.
- [ ] `math/big` — Arbitrary-precision integers and rationals.
- [ ] `mime` — Parse and format media types and parameters.
- [ ] `mime/multipart` — Stream multipart messages and HTTP file uploads.
- [ ] `net/netip` — Value types for IPv4 and IPv6 addresses, address-port pairs, and CIDR prefixes.
- [ ] `text/template` — Render plain-text templates with substitutions, conditions, and loops.

### Runtime in Baf

Port opportunistically as files are touched or prerequisites pay off elsewhere. `runtime/` will be replaced on top of `unsafe`, `atomic`, `sys`, `std/hint`, and `runtime fn`. Runtime-mode functions are done: the compiler enforces no allocation, write barriers, GC frames, safepoints, or calls to non-runtime functions, supports `extern runtime fn`, compiles `std/runtime` into every program (optimized even in debug builds), and lets `extern fn` definitions there export C-ABI symbols. [Rules](SPEC.md) · [Checks](compiler/src/sema/typechecker_runtime_mode.cpp) · [Hints](std/hint/hint.baf)

Done:
- **Comparison and pointer equality.** `baf_rt_memcmp`, `baf_rt_compare_strings`, and `baf_rt_ptr_eq`. [runtime.baf](std/runtime/runtime.baf)
- **Check panics.** Bounds, slice bounds, nil interface, nil pointer, divide-by-zero, and negative-shift panics with source locations. [panic.baf](std/runtime/panic.baf)
- **String switches.** `baf_str_switch_short` and `baf_str_switch_long`. [switch.baf](std/runtime/switch.baf)
- **Interface method table lookups.** `baf_rt_itab_find`. [iface.baf](std/runtime/iface.baf)
- **Test hooks.** `baf_rt_test_begin`, `baf_rt_test_end`, and `baf_rt_test_summary`. [testing.baf](std/runtime/testing.baf)
- **Maps.** Compiler-specialized generic Baf maps. Small (~4-entry) maps are slower than the old C++ implementation, which stored small tables inline. [map.baf](std/runtime/map.baf)
- **Sockets.** Socket calls and descriptor lifecycle in `std/net` over `sys`; the netpoller stays in C++ behind `baf_netpoll_*`. [socket.linux.baf](std/net/socket.linux.baf)

Port one remaining group at a time, deleting its C++ implementation once e2e tests and benchmarks pass. After the last port, remove the inline fast-path list and the C++ 2-field struct argument adapter. [Runtime link step](compiler/src/codegen/llvm_codegen.cpp) · [Runtime C API](runtime/include/baf_runtime.h)

Prerequisites:
- [ ] **Threads and contexts.** Intrinsics for thread pointer access, task context switching, and thread creation, plus naked functions or module-level assembly. [sys.cpp](runtime/src/sys.cpp) · [signal.cpp](runtime/src/signal.cpp)
- [ ] **SIMD vector types.** Needed for byte search and JSON scanning.

Possible now:
- [ ] **String and slice helpers.** Port memory copy/move/set, trailing-zero count, string concat, `str`/`[]u8` conversions, slice growth, interface equality, and `baf_rt_uncomparable_panic`. Keep SIMD byte-search paths in C++ until vector types land, and keep weak `memcpy`/`memmove`/`memset`/`memcmp` stubs for LLVM-generated calls until replaced. [slice.cpp](runtime/src/slice.cpp) · [mem.cpp](runtime/src/mem.cpp) · [mem_stubs.cpp](runtime/src/mem_stubs.cpp)
- [ ] **Formatting and remaining panics.** Port `printf`, `sprintf`, `baf_rt_fmt_args_from_any`, `baf_rt_write_stdout`, float formatting, `baf_rt_panic_str`, and `baf_rt_panic_arg`. [io.cpp](runtime/src/io.cpp) · [format_float.cpp](runtime/src/format_float.cpp)
- [ ] **Process startup, time, and spawning.** Port argv/env access, vDSO clock lookup, wall-clock/sleep helpers, and `baf_os_spawn` (which must not allocate or pause between `clone` and `execve`). [os.cpp](runtime/src/os.cpp) · [time.cpp](runtime/src/time.cpp)

After machine-level operations:
- [ ] **JSON scanning.** Port `baf_json_scan_string` once SIMD vector types land. [json.cpp](runtime/src/json.cpp)
- [ ] **Signals.** Port signal subscription and the `baf_signal_restorer` assembly trampoline. [signal.cpp](runtime/src/signal.cpp)
- [ ] **Scheduler, netpoller, and OS slab allocator.** Port task creation, parking, timers, cancellation, netpoller, shared threading hooks, and `baf_os_alloc`/`baf_os_free`. [tasks.cpp](runtime/src/tasks.cpp) · [thread_state.cpp](runtime/src/thread_state.cpp) · [alloc.cpp](runtime/src/alloc.cpp)
- [ ] **Garbage collector.** Port allocation, spans, marking, and sweeping last, with `BAF_GC_VERIFY` coverage throughout. [GC design](design/gc.md)

### Platforms

- [ ] **macOS and Windows.** Expand after Linux CLI and server programs are solid.
