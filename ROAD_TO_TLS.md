# Road to TLS

This roadmap expands the `net/tls` goal in [ROADMAP.md](ROADMAP.md) into the packages and milestones needed to serve HTTPS and make verified HTTPS requests from Baf.

Target TLS 1.3, implemented in Baf on top of `net.Conn` and `net.Listener`, with the existing freestanding static executable model on Linux x86-64 and AArch64. The first release should support hybrid post-quantum key agreement, full handshakes with server certificates, certificate and hostname verification, and HTTP/1.1. [TLS 1.3 specification (RFC 9846, superseding RFC 8446)](https://www.rfc-editor.org/rfc/rfc9846.html)

## Post-quantum direction

Key agreement and authentication have separate migration paths. Hybrid key agreement protects recorded traffic against future quantum attacks, even while today's certificates use classical signatures. Post-quantum authentication is also needed to resist impersonation by an attacker with a quantum computer during future handshakes. NIST's transition plan calls for retiring quantum-vulnerable public-key algorithms from its standards by 2035, with earlier transitions for high-risk systems. [NIST IR 8547](https://csrc.nist.gov/pubs/ir/8547/final)

- **Key agreement.** Make `X25519MLKEM768` the first implemented TLS group and the preferred group in the first public release. It combines X25519 with standardized ML-KEM-768. Provide a policy that requires hybrid key agreement. Classical-only P-256 and X25519 remain available for TLS 1.3 interoperability under the compatibility policy. [RFC 10024](https://www.rfc-editor.org/rfc/rfc10024.html)
- **Authentication.** Implement ML-DSA and its X.509 certificate support alongside the classical signature schemes. Implement ML-DSA TLS authentication as soon as its TLS specification is published, in the first release if available. The TLS document is in the RFC Editor queue as of December 2026. [RFC 9881](https://www.rfc-editor.org/rfc/rfc9881.html) · [TLS ML-DSA specification status](https://datatracker.ietf.org/doc/draft-ietf-tls-mldsa/)
- **Symmetric encryption.** Prefer AES-256-GCM or ChaCha20-Poly1305 when available. Retain AES-128-GCM, which TLS 1.3 requires and NIST still considers appropriate. SHA-2, HMAC, and HKDF remain relevant. [NIST PQC FAQ](https://csrc.nist.gov/projects/post-quantum-cryptography/faqs)
- **Compatibility scope.** Keep classical public-key support focused on the required TLS 1.3 algorithms and certificate chains encountered in practice. Exclude TLS 1.2 and earlier, RSA key transport, finite-field Diffie-Hellman, RC4, CBC cipher suites, SHA-1 signatures, and pre-standard Kyber and Dilithium variants.
- **Algorithm migration.** Keep key agreement groups, AEAD and transcript hashes, signature schemes, and certificate algorithm identifiers independent. Each has its own supported algorithms and policy. Use published algorithm encodings and combiners, and make algorithms replaceable without changing the stream or HTTP interfaces.

## Already in place

- [x] `crypto/rand` — `rand.fill` obtains secure random bytes from Linux `getrandom` and reports errors. Use it for keys and handshake randomness. [Package](std/crypto/rand/rand.baf)
- [x] `encoding/binary` — Big- and little-endian integer reads and writes. [Package](std/encoding/binary/binary.baf)
- [x] `encoding/pem` — Decode certificates and private keys from textual blocks, including bundles of certificates. [Package](std/encoding/pem/pem.baf)
- [x] `io`, `bytes`, `bufio` — Stream interfaces, exact-length reads, and buffering. [I/O](std/io/io.baf) · [Buffering](std/bufio/bufio.baf)
- [x] `time` — Wall-clock time for certificate validity and monotonic time for deadlines. [Package](std/time/time.baf)
- [x] `net` — IPv4 and IPv6 TCP streams with task-aware socket I/O. [Connections](std/net/net.baf) · [Sockets](std/net/socket.linux.baf)
- [x] `task`, `sync` — Structured concurrency, cancellation, deadlines, and mutual exclusion. [Tasks](std/task/task.baf) · [Synchronization](std/sync/sync.baf)
- [x] `net/http` — The HTTP/1.x server already accepts a `net.Listener` and serves each connection in a separate task. [Server](std/net/http/http.baf)
- [x] **Arithmetic.** Fixed-size numeric arrays, wrapping integer arithmetic, and `math.mul_high` for the upper half of a 64-bit product. [Arrays and integers](SPEC.md) · [Math](std/math/math.baf)

## 1. Cryptographic foundations

- [x] `hash` — A shared interface for incremental hashes with `write`, `sum`, `reset`, `size`, and `block_size` operations. Support hashing a handshake transcript without losing its state. [Package](std/hash/hash.baf)
- [x] `crypto/sha256` — SHA-256 with one-shot and incremental APIs. [Package](std/crypto/sha256/sha256.baf) · [FIPS 180-4](https://csrc.nist.gov/pubs/fips/180-4/upd1/final)
- [x] `crypto/sha512` — SHA-384 and SHA-512 for additional cipher suites and certificate signatures. [Package](std/crypto/sha512/sha512.baf)
- [x] `crypto/sha3` — SHA3-224, SHA3-256, SHA3-384, SHA3-512, SHAKE128, and SHAKE256 for ML-KEM and ML-DSA. Provides one-shot and incremental hashes, streaming extendable output, and SHAKE state cloning and reset. [Package](std/crypto/sha3) · [FIPS 202](https://csrc.nist.gov/pubs/fips/202/final)
- [x] `crypto/subtle` — Constant-time comparison, integer selection, conditional copy, and byte-wise XOR for secrets, MACs, and authentication tags. HMAC uses the shared comparison. [Package](std/crypto/subtle/subtle.baf)
- [x] `crypto/hmac` — Incremental and one-shot HMAC over `hash`, with constant-time MAC comparison and known-answer tests for SHA-256, SHA-384, and SHA-512. Used for TLS Finished messages. [Package](std/crypto/hmac/hmac.baf) · [Tests](std/crypto/hmac/hmac.test.baf)
- [x] `crypto/hkdf` — HKDF extract, expand, and combined key derivation for traffic secrets and keys, with the 255-block output limit and published SHA-256 test vectors. [Package](std/crypto/hkdf/hkdf.baf) · [RFC 5869](https://www.rfc-editor.org/rfc/rfc5869.html)
- [ ] **Secret arithmetic and storage.** Use fixed-size limbs and controlled carry propagation for secret-dependent calculations. Review optimized machine code for secret-dependent branches and memory accesses. Add targeted compiler intrinsics where needed for constant-time operations and clearing owned key buffers without optimization removing the stores. Minimize copies of sensitive values and document the limits of erasure under the GC.

First milestone — **Complete.** SHA-2, SHA-3, SHAKE, HMAC, and HKDF pass known-answer tests, providing the foundations for the TLS key schedule and post-quantum primitives.

## 2. Record encryption and public-key cryptography

### Authenticated encryption

- [x] `crypto/cipher` — An AEAD interface for sealing and opening messages with associated data. `open` verifies the tag before writing any plaintext and returns a shared authentication error. Output appends to a destination slice. In-place operation is allowed and inexact overlap panics. Wrong nonce sizes and oversized plaintexts panic in `seal`. [Package](std/crypto/cipher/cipher.baf)
- [ ] `crypto/aes` — AES-128 and AES-256 encryption with a constant-time portable implementation. [FIPS 197](https://csrc.nist.gov/pubs/fips/197/final)
- [ ] `crypto/cipher` (GCM) — Authenticated encryption using AES and GHASH, including authentication of record headers and correct handling of nonces and length limits. [SP 800-38D](https://csrc.nist.gov/pubs/sp/800/38/d/final)
- [x] `crypto/chacha20poly1305` — ChaCha20-Poly1305 AEAD, including the underlying ChaCha20 and Poly1305 primitives, with branch-free 64-bit-limb Poly1305. Passes the RFC 8439 vectors, Poly1305 carry edge cases, and a length and associated-data sweep against OpenSSL. Seals about 400 MB/s for 16 KiB records on x86-64 without SIMD. [Package](std/crypto/chacha20poly1305) · [RFC 8439](https://www.rfc-editor.org/rfc/rfc8439.html)

Implement `TLS_AES_256_GCM_SHA384` for the initial hybrid handshake and support `TLS_CHACHA20_POLY1305_SHA256` and mandatory `TLS_AES_128_GCM_SHA256` for the release.

### Key agreement and signatures

- [ ] `crypto/mlkem` — ML-KEM-768 key generation, encapsulation, and decapsulation per FIPS 203, including input validation and constant-time implicit rejection. Implement the lattice arithmetic, sampling, NTT, and encoding needed by the standard. Add ML-KEM-1024 for higher-margin groups when selected for support. [FIPS 203 and errata](https://csrc.nist.gov/pubs/fips/203/final)
- [ ] `crypto/mldsa` — ML-DSA signing, verification, and key generation per FIPS 204, starting with ML-DSA-65. Support the standardized parameter sets used by peer certificates, strict encodings, secure randomness, and side-channel-reviewed signing. [FIPS 204 and errata](https://csrc.nist.gov/pubs/fips/204/final)
- [ ] **Multiprecision arithmetic.** Implement the fixed-width field and modular arithmetic needed by elliptic curves and RSA. A general `math/big` package can follow separately. Keep private-key computations constant time, including modular reduction and inversion.
- [ ] `crypto/ecdh` — X25519 for hybrid key agreement and P-256 for the required TLS 1.3 compatibility group. Validate peer public keys and reject an all-zero X25519 shared secret. [RFC 7748](https://www.rfc-editor.org/rfc/rfc7748.html)
- [ ] `crypto/ecdsa` — P-256 signature generation and verification for TLS 1.3 compatibility, with validated public keys and secure nonces. Add P-384 as needed for verifying deployed certificate chains.
- [ ] `crypto/rsa` — Limit initial RSA work to the signature operations needed for TLS 1.3 compatibility. Support PKCS#1 v1.5 signature verification for certificates and RSA-PSS signing and verification for existing TLS credentials. Use SHA-256, SHA-384, and SHA-512 as applicable, with strict signature encoding checks, supported key-size bounds, and protected private-key operations. [RFC 8017](https://www.rfc-editor.org/rfc/rfc8017.html)

Second milestone — ML-KEM, ML-DSA, X25519, the AEADs, and the required classical compatibility algorithms pass independent test vectors, including invalid ciphertexts, malformed public keys, and invalid signatures. [TLS algorithm requirements](https://www.rfc-editor.org/rfc/rfc9846.html#section-9.1)

## 3. Certificates and trust

- [ ] `encoding/asn1` — General-purpose strict DER decoding for tag-length-value fields, integers, sequences, sets, bit strings, object identifiers, and ASN.1 time values. Bound nesting and input sizes, reject malformed lengths and encodings, and add encoding where needed for keys and signatures. X.509 currently uses a bounded internal DER reader. [Current reader](std/crypto/x509/der.baf)
- [x] `crypto/x509` (certificates) — Parse DER certificates and PEM chains, including subject and issuer, validity, public key metadata, signature algorithms, extensions, and the original signed bytes. [Package](std/crypto/x509/x509.baf)
- [x] `crypto/x509` (public key metadata) — Parse standalone SubjectPublicKeyInfo and preserve algorithm identifiers, parameters, and key bytes. [Package](std/crypto/x509/x509.baf)
- [ ] `crypto/x509` (keys) — Decode and validate algorithm-specific public keys and unencrypted PKCS#8, PKCS#1 RSA, and SEC1 EC private keys. Check that the selected server private key matches its leaf certificate.
- [ ] `crypto/x509` (post-quantum keys and certificates) — Support ML-DSA algorithm identifiers, public and private key formats, and signature verification in X.509 chains per RFC 9881. Keep certificate parsing and path building independent of individual signature algorithms. Prepare for larger keys, signatures, and certificate chains. [RFC 9881](https://www.rfc-editor.org/rfc/rfc9881.html)
- [ ] `crypto/x509` (verification) — Build a bounded chain to a trusted root using peer-supplied intermediates. Verify signatures, validity, basic constraints, path length, key usage, extended key usage, name constraints, certificate policies, and critical extensions. Reject chains using unsupported critical features or disallowed algorithms. [RFC 5280](https://www.rfc-editor.org/rfc/rfc5280.html)
- [ ] **Authentication policy.** Support independent constraints on leaf handshake signatures, certificate signatures along the verified chain, and trust anchor public keys. A policy requiring post-quantum authentication must reject any path that relies on a classical-only signing key or signature. A post-quantum leaf alone is insufficient when a classical CA can issue an impersonating certificate.
- [x] `crypto/x509` (identity) — Match the original requested DNS name or IP address against the subject alternative names. Support ASCII DNS names and internationalized A-labels, case-insensitive DNS matching, a wildcard for one entire leftmost label, and exact binary IP matching, with no Common Name fallback. [Package](std/crypto/x509/identity.baf) · [RFC 9525](https://www.rfc-editor.org/rfc/rfc9525.html)
- [x] `crypto/x509` (certificate pools) — Store explicitly supplied certificates, deduplicate by DER fingerprint, and import PEM bundles. [Package](std/crypto/x509/pool.baf)
- [ ] **System trust stores.** Load root certificates from common Linux distribution CA bundles and directories. Integrate custom certificate pools and keep intermediates supplied by peers separate from trusted roots. Return a verification error if the required trust store is unavailable or no trust path exists. Document the certificate revocation policy and its limitations.

Third milestone — Verify real RSA and ECDSA certificate chains using Linux trust roots and a local test CA. Verify ML-DSA chains under a dedicated post-quantum test CA. Reject untrusted, expired, incorrectly issued, wrong-host, and malformed chains, and reject classical-only or mixed vulnerable paths when post-quantum authentication is required.

## 4. TLS 1.3 protocol

### Handshake

- [ ] **Wire format.** Add bounded readers and writers for TLS records and handshake messages, including 24-bit lengths, vectors, and extensions. Handle arbitrary TCP fragmentation and coalescing.
- [ ] **Negotiation.** Implement `ClientHello`, `ServerHello`, version selection, cipher suites, supported groups, key shares, signature schemes, server name indication (SNI), and application-layer protocol negotiation (ALPN).
- [ ] **Hybrid key agreement.** Implement `X25519MLKEM768` for both client and server according to the standardized wire layout and shared-secret construction. Prefer it over classical-only groups and enforce a policy requiring hybrid key agreement throughout negotiation, including `HelloRetryRequest`. A failed hybrid handshake must never trigger an automatic retry with weaker parameters. [RFC 9954](https://www.rfc-editor.org/rfc/rfc9954.html) · [RFC 10024](https://www.rfc-editor.org/rfc/rfc10024.html)
- [ ] **Key schedule.** Implement TLS-specific HKDF labels, transcript hashing, handshake and application traffic secrets, directional keys, IVs, and Finished verification.
- [ ] **Handshake state machines.** Implement client and server full handshakes, including `EncryptedExtensions`, `Certificate`, `CertificateVerify`, and `Finished`, with strict ordering and transcript authentication. Verify the server's certificate chain and identity before exposing the connection to applications. Reply with an empty certificate list if the server requests client authentication and no client certificate is configured.
- [ ] **Post-quantum authentication.** Add ML-DSA signature negotiation and `CertificateVerify`, credential selection, and certificate-chain policy enforcement using the published TLS binding when available. Test with a post-quantum trust anchor and a fully post-quantum chain. Keep provisional draft interoperability confined to development until the binding is published. [TLS ML-DSA specification status](https://datatracker.ietf.org/doc/draft-ietf-tls-mldsa/)
- [ ] **Compatibility.** Handle `HelloRetryRequest`, including cookies and transcript reconstruction, compatibility ChangeCipherSpec records, unknown extensions where permitted, and peers offering unsupported versions or algorithms. Support a full handshake when the peer offers session resumption.

### Record layer

- [ ] **Encryption.** Implement record protection using the negotiated AEAD, per-direction sequence numbers and nonces, inner content types, padding, and epoch changes. Enforce record and per-key usage limits.
- [ ] **I/O.** Reassemble fragmented handshake messages and stream authenticated application data across records. Handle short reads, partial writes, and failures without reusing a nonce or corrupting the stream.
- [ ] **Post-handshake messages.** Process `KeyUpdate`, including updates requested by a peer. Accept and discard unused `NewSessionTicket` messages within defined resource limits.
- [ ] **Closure and alerts.** Implement protocol alerts and `close_notify`. Report truncation if the transport ends without a valid TLS shutdown, and make fatal protocol errors terminal.

Fourth milestone — Replay the intermediate secrets and records in [RFC 8448](https://www.rfc-editor.org/rfc/rfc8448.html). Exchange authenticated application data using `X25519MLKEM768` with an independent TLS implementation in both client and server roles on loopback TCP. When the ML-DSA TLS binding is published, demonstrate a handshake with both post-quantum key agreement and post-quantum authentication.

## 5. `net/tls` package

- [ ] **Configuration.** Provide certificate chains, signing keys, trust roots, expected server name, and ALPN preferences. Prefer hybrid key agreement by default while permitting classical TLS 1.3 for peers that lack hybrid support. Provide an explicit policy requiring hybrid exchange and an independent policy requiring post-quantum authentication when supported, so applications can opt into stricter guarantees without changing their I/O code. Define configuration ownership for concurrent connections.
- [ ] **Connections.** Provide client and server wrappers around an existing `net.Conn`, a `dial` convenience function, and an explicit `handshake` operation. Implement `net.Conn`'s `read`, `write`, `close`, `local_addr`, and `remote_addr` methods.
- [ ] **Listeners.** Wrap `net.Listener` with TLS configuration. Perform the handshake in the connection's task, either explicitly or on first I/O, so a slow client cannot stall the accept loop.
- [ ] **Task integration.** Preserve `task` cancellation and deadline errors throughout handshake and record I/O. Bound handshake time, certificate chain size, and buffered data. Support simultaneous reads and writes, serialize operations that share TLS state, and make close interrupt blocked operations.
- [ ] **Connection state.** Expose the negotiated version, cipher suite, key agreement group, peer signature scheme, ALPN protocol, peer certificates, and verified chains after a successful handshake. Report key agreement and authentication separately so callers can distinguish hybrid confidentiality from fully post-quantum authentication.
- [ ] **Lifecycle.** Close the underlying connection on failed or canceled handshakes, define partial I/O semantics, and make cleanup safe if several tasks encounter an error or close concurrently. Bound graceful shutdown so it cannot stall server shutdown.

Fifth milestone — Baf programs can connect with TLS to independently configured peers and serve TLS connections using the same interface as ordinary TCP. Clients verify the Baf server's certificate. Cancellation, failed handshakes, concurrent I/O, and shutdown leave no stuck tasks or leaked sockets.

## 6. DNS and HTTPS

The DNS resolver and HTTP client can be developed alongside the cryptographic packages. TLS can be tested using loopback and explicit addresses with a configured server name while DNS is being implemented.

- [ ] `net` (UDP) — Add the task-aware datagram I/O needed by DNS, including IPv4, IPv6, cancellation, and deadlines.
- [ ] `net.lookup_ip` — Extend the `/etc/hosts` resolver to read `/etc/resolv.conf` and resolve A and AAAA records. Handle CNAMEs, response validation, retransmission, bounded parsing and retries, and TCP fallback for truncated DNS replies. Keep resolution and connection attempts within the caller's task deadline. [Current resolver](std/net/resolve.baf)
- [ ] `net/http` (client) — Restore HTTP/1.1 requests and responses, streaming bodies, keep-alive, connection pooling, and cancellation over `net.Conn`.
- [ ] `net/http` (HTTPS client) — Select TLS from the URL scheme, verify the URL hostname or IP address, send SNI for DNS names, negotiate HTTP/1.1 with ALPN, and pool connections by origin and TLS configuration. Propagate verification failures and never fall back to plaintext after a TLS error.
- [ ] `net/http` (HTTPS server) — Accept a TLS listener through the existing `Server.serve` API and provide a `listen_and_serve_tls` convenience function. Apply handshake deadlines and integrate with graceful shutdown. [Current server](std/net/http/http.baf)
- **HTTP body compression.** Follow the compression priorities in [ROADMAP.md](ROADMAP.md#3-networking-and-tls). DEFLATE and gzip provide the interoperability foundation, Zstandard is the next priority for dynamic responses, and Brotli follows for static assets.
- [x] `net/http/httptest` (HTTP) — Synthetic server requests, response recorders with committed header snapshots, and task-scoped loopback HTTP servers. [Package](std/net/http/httptest/httptest.baf)
- [ ] `net/http/httptest` (HTTPS) — Start local TLS test servers with a test CA and preconfigured trust in the client for reproducible HTTPS tests.

Sixth milestone — A Baf HTTP client can fetch a public HTTPS URL with system roots and a valid hostname, and curl can fetch an HTTPS response served by Baf. Keep the automated equivalents local and deterministic using a test CA.

## Verification and release

Add tests as each package lands, with the following checks before declaring TLS ready for public use.

- [ ] **Cryptographic vectors.** Cover published known-answer vectors and applicable [Wycheproof](https://github.com/C2SP/wycheproof) cases for each cryptographic primitive. Include [NIST ACVP vectors](https://github.com/usnistgov/ACVP-Server/tree/master/gen-val/json-files) for ML-KEM and ML-DSA, malformed inputs, implicit rejection, and adversarial edge cases.
- [ ] **Parsing and protocol tests.** Fuzz DER, certificate chains, DNS responses, and TLS messages. Exercise truncated input, oversized lengths, duplicate extensions, unexpected messages, authentication failure, wrong names and roots, expired certificates, and interrupted handshakes, including fragmentation of larger hybrid key shares and post-quantum chains. Invalid input should return an error with bounded memory and CPU use.
- [ ] **Interoperability.** Test both client and server against OpenSSL and Go's TLS implementation for each supported cipher suite, group, and signature scheme where supported by the reference implementation. Test negotiated hybrid key agreement, strict-policy rejection of classical-only peers, downgrade attempts, and compatibility handshakes. Include key updates and large streamed bodies.
- [ ] **Baf regression coverage.** Add the new packages to [the end-to-end test runner](tests/run_e2e.sh). Run `baf test`, the compiler test suite, and the relevant networking benchmarks in debug and optimized builds on both Linux architectures, with GC verification runs and connection lifecycle stress tests.
- [ ] **Performance.** Benchmark hashing, AEAD, key agreement, signatures, handshake latency, and HTTPS throughput. Optimize using SIMD and hardware cryptography after the portable paths are verified, with feature detection and tested fallbacks on both targets.
- [ ] **Security review.** Review the cryptographic code, emitted machine code, certificate validation, protocol state machines, memory handling, and resource limits independently before enabling general-purpose TLS use. Confirm hybrid key agreement and stricter negotiation policy are ready at first release. Document supported algorithms, trust store behavior, post-quantum authentication availability, limitations, and error handling in the [standard library reference](std/README.md).
- [ ] **Migration review.** Revisit TLS and NIST algorithm guidance before each release. Track deployment of post-quantum trust anchors, and tighten classical-only defaults as interoperability permits. Test removal of individual algorithms without breaking other supported handshakes or certificate paths.

## Later

- [ ] Mutual TLS, including client certificate selection and client identity verification.
- [ ] TLS 1.3 session resumption with tickets and PSK key exchange, followed by a separate decision on 0-RTT and replay protection.
- [ ] Additional standardized hybrid groups (`SecP256r1MLKEM768`, `SecP384r1MLKEM1024`) as interoperability or higher assurance demands.
- [ ] Composite ML-DSA certificates and signatures, using [RFC 10073](https://www.rfc-editor.org/rfc/rfc10073.html) and the published TLS binding when available. [TLS composite signature specification status](https://datatracker.ietf.org/doc/draft-ietf-tls-composite-mldsa/)
- [ ] Standalone ML-KEM TLS groups and alternate post-quantum algorithms as their TLS profiles are published and deployment needs emerge. Track Merkle Tree Certificates and their use in the public Web PKI. [Standalone ML-KEM status](https://datatracker.ietf.org/doc/draft-ietf-tls-mlkem/) · [Merkle Tree Certificates status](https://datatracker.ietf.org/doc/draft-ietf-plants-merkle-tree-certs/)
- [ ] Encrypted private key formats.
- [ ] Certificate generation, CSRs, and advanced revocation support (OCSP and CRLs).
- [ ] HTTP/2 over ALPN, and HTTP/3 and QUIC as separate transport work.
