# Roadmap

Remaining work for Baf across language features, networking, tooling, and libraries.

## 1. API-shaping language features

- [x] **Primitive-backed unions.** Run-time conversion, variant names, methods, generic enums, and comparable payload equality are implemented. See [design/enums.md](design/enums.md).
- [ ] **Array follow-ups.** `[...]T{}` literals and length generics (`==` and map keys are done).
- [ ] **Typed channels and `select` (as needed).** Or perhaps send, recv := make(chan, int) or something along those lines; syntax fully undecided right now

## 2. Networking and TLS

- [ ] **`net/http` and resolver follow-ups.** Transparent gzip decoding, public suffix list for `cookiejar`, env proxies, `Expect: 100-continue`, `Transport` hook; Happy Eyeballs (RFC 6724) and DNS caching.
- [ ] **`net/tls` release readiness.**
  - AArch64 test suites and assembly review (including the AArch64 `clone` path in [insncount](std/crypto/internal/insncount)).
  - `crypto/x509`: RFC 4518 string preparation for `DirectoryName` comparisons, caller-selected initial policy OIDs, and policy qualifier outputs.
  - Post-quantum authentication: recheck the ML-DSA TLS binding and code points once [draft-ietf-tls-mldsa](https://datatracker.ietf.org/doc/draft-ietf-tls-mldsa/) is final, and verify hybrid key agreement + PQ auth against it.
  - Vectors: finish KAT, [Wycheproof](https://github.com/C2SP/wycheproof), and NIST ACVP coverage (including malformed inputs and implicit rejection).
  - Fuzzing: coverage guidance and fuzz targets for `net/http` request/response parsing.
  - Interoperability: cover remaining cipher suites, groups, signature schemes, strict-policy rejections, and downgrades in [tools/tls_interop.sh](tools/tls_interop.sh).
  - Regression & security: run full debug/optimized suites on both Linux architectures, complete independent security review, document algorithms/limits in [std/README.md](std/README.md), and revisit TLS/NIST guidance and post-quantum trust anchors before each release.
- [ ] **TLS performance (AArch64).** x86-64 AES-NI/PCLMULQDQ, P-256 Montgomery/table, `bigmod`, cipher preference, record scratch reuse, non-blocking `getrandom`, `runtime fn` hot crypto loops, and fixed key-schedule HMAC are done (Linode 1 vCPU: keep-alive `9,902 req/s` vs Go `9,602` at `36.5%` vs `65.4%` CPU; `--disable-keepalive` `1,320 req/s` / `76.0 ms` vs paired Go `1,119 req/s` / `89.8 ms`). AArch64 crypto extensions/SIMD and AArch64 benchmarking remain.
- [ ] **TLS & ACME follow-ups.**
  - Client-side TLS 1.3 resumption, BoGo shim ticket wiring, and a separate decision on 0-RTT (server-side stateless `psk_dhe_ke` tickets are done).
  - Additional hybrid groups (`SecP256r1MLKEM768`, `SecP384r1MLKEM1024`), standalone ML-KEM groups, Merkle Tree Certificates, ECH, composite ML-DSA certificates ([RFC 10073](https://www.rfc-editor.org/rfc/rfc10073.html)), encrypted private key formats, and OCSP/CRL revocation.
  - ACME: RSA certificate keys (needs RSA key generation in `crypto/rsa`), IP address identifiers ([RFC 8738](https://www.rfc-editor.org/rfc/rfc8738.html)), `dns-persist-01` once stable ([draft](https://datatracker.ietf.org/doc/draft-ietf-acme-dns-persist/)), shared `Cache` backends (SQL, object storage, KV stores), and a local development CA (`mkcert`-style) built on `create_certificate`.
  - HTTP/2 over ALPN; HTTP/3 and QUIC.
- [ ] **HTTP content negotiation.** `Accept-Encoding` selection, `Content-Encoding`/`Vary`, and streaming gzip/zstd/brotli.
- [ ] **`compress/zstd` and `compress/brotli`.** Streaming compression and decompression.

## 3. Tooling

- [ ] **Lockfile and dependencies.** `baf.lock` (commits and checksums) and diamond resolution ([project.baf](compiler/driver/project.baf)).
- [ ] **Package-level incremental builds.** Reuse unchanged package objects ([cache.baf](compiler/driver/cache.baf)).
- [ ] **Compiler-backed LSP.** `baf lsp` ([lsp.baf](compiler/driver/lsp.baf)) has diagnostics, formatting, hover types, and adding and removing imports. Definition, references and rename need the positions of names in the syntax tree; completion needs a parser that keeps what it read of incomplete code. Then remove the JS source index of [vscode-extension](vscode-extension/README.md).

## 4. Later

- [ ] **Stdlib:** `archive/tar`, `archive/zip`, `container/deque`, `container/heap`, `database/sql`, `encoding/xml`, `math/big`, `mime`, `net/netip`.
- [ ] **Platforms:** macOS and Windows after Linux CLI and server support is solid.
