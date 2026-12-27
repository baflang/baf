# Roadmap

Remaining work for Baf across language features, networking, tooling, and libraries.

## 1. API-shaping language features

- [x] **Primitive-backed unions.** Run-time conversion, variant names, methods, generic enums, and comparable payload equality are implemented. See [design/enums.md](design/enums.md).
- [ ] **Array follow-ups.** `[...]T{}` literals and length generics (`==` and map keys are done).
- [x] **Channels and waiting on several.** `task.Channel<T>`, `task.select` and `task.select_each` are library code without new syntax. See [design/channels.md](design/channels.md).

## 2. Networking and TLS

- [ ] **`net/http` and resolver follow-ups.** Transparent gzip decoding, public suffix list for `cookiejar`, env proxies, `Expect: 100-continue`, `Transport` hook; Happy Eyeballs (RFC 6724) and DNS caching.
- [ ] **`net/tls` release readiness.**
  - AArch64 test suites and assembly review (including the AArch64 `clone` path in [insncount](std/crypto/internal/insncount)).
  - `crypto/x509`: RFC 4518 string preparation for `DirectoryName` comparisons, caller-selected initial policy OIDs, and policy qualifier outputs.
  - Post-quantum authentication: recheck the ML-DSA TLS binding and code points once [draft-ietf-tls-mldsa](https://datatracker.ietf.org/doc/draft-ietf-tls-mldsa/) is final, and verify hybrid key agreement + PQ auth against it.
  - Vectors: finish KAT and NIST ACVP coverage (including malformed inputs and implicit rejection).
  - Fuzzing: coverage guidance and fuzz targets for `net/http` response parsing.
  - Interoperability: cover remaining cipher suites, groups, signature schemes, strict-policy rejections, and downgrades in [tools/tls_interop.sh](tools/tls_interop.sh).
  - Regression & security: run full debug/optimized suites on both Linux architectures, complete independent security review, document algorithms/limits in [std/README.md](std/README.md), and revisit TLS/NIST guidance and post-quantum trust anchors before each release.
- [ ] **TLS performance (AArch64).** x86-64 AES-NI/PCLMULQDQ, P-256 Montgomery/table, `bigmod`, cipher preference, record scratch reuse, non-blocking `getrandom`, `runtime fn` hot crypto loops, and fixed key-schedule HMAC are done (Linode 1 vCPU: keep-alive `9,902 req/s` vs Go `9,602` at `36.5%` vs `65.4%` CPU; `--disable-keepalive` `1,320 req/s` / `76.0 ms` vs paired Go `1,119 req/s` / `89.8 ms`). AArch64 has SHA-256 and AES-GCM (AES and PMULL) instructions; SHA-512 instructions, vectorized ChaCha20 and benchmarking on AArch64 hardware remain.
- [ ] **TLS & ACME follow-ups.**
  - Client-side TLS 1.3 resumption, BoGo shim ticket wiring, and a separate decision on 0-RTT (server-side stateless `psk_dhe_ke` tickets are done).
  - Additional hybrid groups (`SecP256r1MLKEM768`, `SecP384r1MLKEM1024`), standalone ML-KEM groups, Merkle Tree Certificates, ECH, composite ML-DSA certificates ([RFC 10073](https://www.rfc-editor.org/rfc/rfc10073.html)), encrypted private key formats, and OCSP/CRL revocation.
  - ACME: RSA certificate keys (needs RSA key generation in `crypto/rsa`), IP address identifiers ([RFC 8738](https://www.rfc-editor.org/rfc/rfc8738.html)), `dns-persist-01` once stable ([draft](https://datatracker.ietf.org/doc/draft-ietf-acme-dns-persist/)), shared `Cache` backends (SQL, object storage, KV stores), and a local development CA (`mkcert`-style) built on `create_certificate`.
  - HTTP/2 in `http.Client`, and WebSockets over HTTP/2 ([RFC 8441](https://www.rfc-editor.org/rfc/rfc8441.html)); HTTP/3 and QUIC.
- [ ] **HTTP content negotiation.** `Accept-Encoding` selection, `Content-Encoding`/`Vary`, and streaming gzip/zstd/brotli. Decoders for zstd have to limit the window to `zstd.http_max_window`.
- [ ] **`compress/brotli`.** Streaming compression and decompression. `compress/zstd` is done, except for dictionaries.
- [ ] **`image/webp` and `image/gif`.** Decoders for uploads in these formats; `image/png` and `image/jpeg` are done. Color profiles, such as Display P3 in photos from phones, are ignored so far.

## 3. Tooling

- [ ] **Package-level incremental builds.** Reuse unchanged package objects ([cache.baf](compiler/driver/cache.baf)).
- [x] **Compiler-backed LSP.** `baf lsp` ([lsp.baf](compiler/driver/lsp.baf)) provides diagnostics, formatting, hover, completion, signature help, definition, type definition, implementation, references, document/workspace symbols, semantic tokens, rename, incremental sync, and adding/removing imports. The JS source index in [vscode-extension](vscode-extension/README.md) has been removed.

## 4. Later

- [ ] **Stdlib:** `container/deque`, `container/heap`, `database/sql`, `encoding/xml`, `math/big`, `mime`.
- [ ] **Web:** `baf build --target web` works for programs without tasks. Open: tasks, which can build on the calls that wait for promises, freeing an element whose listener refers to it while the program still listens, TypeScript declarations, and `baf run` and `baf test`.
- [ ] **Platforms:** macOS and Windows after Linux CLI and server support is solid.
