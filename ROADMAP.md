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
