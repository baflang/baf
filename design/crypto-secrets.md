# Secret arithmetic and storage

Baf's cryptographic packages use fixed-width secret arithmetic. The relevant
public parameters are the algorithm, curve, operand lengths, message lengths
and, in RSA, the public exponent and CRT operand widths. Private-key import
and key generation validate encodings and may reject candidates. Signature
verification processes public values. ECDSA's DER signature encoding depends
on the published signature, and AEAD authentication reports whether a tag
matches.

## Checking the generated code

The optimized standard-library suite enables `BAF_CONSTANT_TIME=1`. On a Linux
host with permission to use hardware instruction counters, the following
command requires the counter and runs the cryptographic tests:

```sh
BAF_CONSTANT_TIME=required ./build/baf test -O std/crypto
```

The [instruction counter](../std/crypto/internal/insncount) uses the calling
thread's retired user-space instructions via `perf_event_open`. The ordinary
suite skips the instruction checks when the counter cannot be opened, as on
some CI virtual machines. Required mode fails in that situation. Run both
build profiles for functional tests.

The allocation-heavy classical checks prepare equal-size inputs at stable
addresses. They count in a forked, single-threaded test process so each
sample starts from the same allocator state, with GC disabled inside the child.
The parent reuses the input storage and interleaves seven samples per input
class, then compares the median counts.

Some CPUs count about one extra instruction per interrupt, so noise grows with
a sample's running time. Samples are therefore kept to about 32 million
instructions. Work of up to two million instructions is repeated 16 times per
sample, resolving less than one instruction per invocation. Slower work is
repeated fewer times; an RSA signature runs once per sample. The smallest
detected difference is four instructions per sample, so a smaller difference
in an RSA signature goes unnoticed. The number of samples increases to 21 and then 61
when needed for counter noise. A failed or empty measurement fails the check.
The ML-DSA kernel tests use the minimum of repeated direct measurements.

The regressions cover:

- Ed25519 signing over zero, maximal, alternating and pseudorandom seeds and
  equal-length messages, and direct scalar multiplication over the same edge
  patterns.
- The X25519 ladder, including zero and small-order inputs, noncanonical points
  and ordinary points, and successful ECDH on X25519, P-256 and P-384. NIST
  scalars include 1, the order minus one, alternating and pseudorandom values.
- Deterministic and hedged P-256 and P-384 ECDSA signing, with the same scalar
  classes, equal-length digests and fixed-length additional randomness. The
  RFC 6979 nonce generator rejects zero or out-of-range candidates, and signing
  retries if either signature component is zero. Counts cover the successful
  fixed-attempt path. Key generation and this rare rejection behavior remain
  variable in the number of attempts.
- RSA PKCS #1 v1.5 and PSS CRT signing with the five Go fixtures, including
  2048-, 2049-, 3072- and 4096-bit keys and unequal prime widths in both orders.
  The additional same-width key check compares independent CRT values and the
  exponentiation check exercises zero, maximal, alternating and random secret
  exponents at a fixed width. RSA signing exposes the prime widths used by its
  modular arithmetic; key import is variable-time and the public-operation
  fault check can fail. Timing across different widths is outside this check.
- AES key expansion and encryption/decryption for all three key sizes, GHASH,
  ChaCha20-Poly1305 sealing, and equal-length comparison and conditional copy.
- Keyed BLAKE2b over keys and messages of equal length. Argon2 starts tasks for
  its lanes, so its tests cannot take the single-threaded snapshots these
  counts need. Argon2i reads memory independently of the password. Argon2id does
  so for the first half of the first pass and Argon2d never, by design.
- ML-KEM-768 decapsulation over valid and mutated ciphertexts and varied seeds.

The optimized x86-64 code review found two LLVM rewrites of arithmetic
selection. Ed25519's point-table scan and final scalar reduction contained
conditional branches. Bigmod's modular reduction could select a source
address, so it could leak even if instruction counts agreed. In the corrected
code `subtle.mask` computes a mask behind a tied-register inline assembly
operand. LLVM sees an arbitrary integer while the machine receives the original
mask. Point, limb and field selection use that value for bitwise operations.
The corrected Ed25519 table scan reads each entry, the reduction reads both
sources, and the X25519 ladder uses arithmetic swaps. Carry propagation uses
fixed-width addition and `math.add_high`. The loop bounds, pointer checks and
buffer overlap checks depend on public sizes and addresses.

Equal counts are regression evidence. Secret-dependent addresses can produce
identical counts, distinct paths can have identical lengths, and some CPUs can
vary instruction latency with operands. Review optimized assembly when the
compiler or supported CPU changes. The `codegen` CLI suite also checks that the
opaque mask and volatile erasure survive both compiler profiles, including a
stack-resident buffer whose last operation is a clear.

## Clearing owned buffers

`crypto/subtle.clear(slice)` clears the elements within the slice's length.
`clear_value(ref)` clears the whole referred-to value including padding. Both
accept types without garbage-collected references and lower to volatile LLVM
memory stores. The stores survive optimization even if there is no subsequent
read ([LLVM volatile memory accesses](https://llvm.org/docs/LangRef.html#volatile-memory-accesses)). The compiler's escape analysis treats the volatile memset as borrowing
its buffer, so clearing does not by itself move local scratch to the heap.
Callers must have exclusive access to the storage while clearing it. Clear
returned key encodings or shared secrets after their final use, including any
extra capacity that has held secret data and is owned by the caller.

The garbage collector is nonmoving. An unreachable object can remain in memory
until collection and reuse. Stack slots, registers and compiler temporaries can
retain values, and slices and value assignments can create additional copies.
The API guarantees erasure of the addressed storage; it cannot find all copies,
erase immutable strings, or control swap, core dumps or the operating system's
copies of data. A panic terminates the process and does not run pending defers,
unless `task.contain` contains it. Then deferred clears run, but a clear that is
not deferred is skipped, and the secret stays in memory until it is collected and
reused. Contained panics carry their message, so never put a secret in one.

| Package | Sensitive storage and explicit erasure | Other storage and lifetime |
| --- | --- | --- |
| `crypto/rand` | Fills caller-provided buffers. Key generators clear their temporary seed or scalar on return when it was copied, including error paths. | Random output passed to the caller belongs to the caller. |
| `crypto/subtle` | The clear intrinsics erase the addressed slice or value. | Comparisons, masks and XOR can use registers and compiler temporaries. |
| `crypto/sha256`, `crypto/sha512`, `crypto/sha3` | Chaining/permutation state and buffered input can hold key material. Reset clears owned buffers, one-shot digests clear their local state, and sum clears its copied finalization state. SHAKE one-shot and reset clear their sponges. | Compression schedules, permutation intermediates, spills, live incremental digests and caller-owned output or clones can retain data. |
| `crypto/blake2b` | Chaining state and buffered input are cleared by reset, by the one-shot digests and in the copy that sum finalizes. | A keyed hash keeps its padded key for its lifetime. Message words and working state can remain on the stack. |
| `crypto/argon2` | Clears the whole memory, the seed block H0, the final block, the intermediate values of H' and the password bytes that the string functions copy. | The password string and the derived key belong to the caller. Copies of blocks in the compression function can remain on the stack. |
| `crypto/hmac` | Key pads, optional hashed long key, intermediate inner digest and owned hash state. One-shot HMAC clears pads and resets the hashes after use. Call `hmac.clear` to discard an incremental MAC. | A caller-supplied hash controls its own reset behavior. MAC outputs belong to the caller. |
| `crypto/hkdf` | One-shot extract's PRK, expand's previous block and reused HMAC are cleared after deriving output. | Separate extract/expand inputs and outputs belong to the caller. |
| `crypto/bigmod` | Clears residue import buffers, Montgomery product and reduction scratch, exponentiation accumulator, selected entry and secret power table. `Nat.clear` clears owned residue limbs. | Live residues, modulus limbs and Montgomery constants remain, including RSA prime moduli. Arithmetic temporaries may be copied. |
| `crypto/ecdh`, `crypto/nistec` | X25519 clears its clamped scalar copy. Scalar validation clears its temporary residue. `PrivateKey.destroy` clears the owned scalar and makes agreement unavailable thereafter, including shallow copies of the key. | The caller owns exported private encodings and shared secrets. NIST projective/affine intermediates and X25519 field elements can remain on the stack or in GC allocations. |
| `crypto/ed25519` | Clears generated seed buffer, derivation digest, nonce digest and hash state, nonce scalar and its byte encoding, and final scalar scratch. | The retained seed, signing scalar and nonce prefix remain for the key's lifetime. Intermediate point/scalar copies and exported seeds can remain. |
| `crypto/ecdsa` | Clears generated private scalar buffer, hedging randomness, RFC 6979 HMAC input and old/current K and V, each nonce candidate and its residue and inverse, and the nonce point's encoded x-coordinate. | The private scalar and its retained encoding remain for the key's lifetime. Point arithmetic intermediates, signature residues and exported scalars can remain. |
| `crypto/rsa` | Clears temporary CRT bases, residues, recombination bytes, fault-check bytes and failed signature output; clears PSS salt and encoding scratch and PKCS #1 encoding. | Retains p, q, Montgomery constants, dp, dq, qinv and q modulo n for signing. Import rejects malformed keys and may leave intermediate GC allocations. Caller-owned encodings and signature output remain. |
| `crypto/aes`, `crypto/cipher`, `crypto/chacha20poly1305` | GCM clears its initial hash-key encoding, tag mask and keystream block. ChaCha clears block 0, the record state and keystream. Poly1305 clears its accumulator and one-time key on finalization. | Expanded AES key, GHASH subkey and ChaCha key remain for the AEAD lifetime. Plaintext/ciphertext buffers belong to the caller. |
| `crypto/mlkem` | Clears generated seed buffer, expanded hash inputs/outputs, implicit-rejection alternate key and re-encryption buffer, CBD sampling buffers, encryption noise vectors and decrypted polynomial. `DecapsulationKey768.destroy` clears d, z and the secret NTT vector. | Live decapsulation keys, caller seed encodings, copies of polynomial scratch and returned shared keys can remain. Public encapsulation material is retained after destruction. |
| `crypto/mldsa` | Clears generated seed and hedging randomness, expanded key-generation seed, secret sampling buffers, per-signature scratch vectors, mask seed/input/output, SHAKE state and copies used for private-key encoding. | Retains seed, K, s1, s2 and t0 for signing. Temporary coefficient copies and exported expanded keys can remain. |
| `crypto/x509` | Clears decoded PEM block storage (including residual Base64 in its capacity), padded EC private scalar, and expanded ML-DSA key used to compare with its seed. | Callers own input DER/PEM. Earlier PEM growth buffers, file-read buffers and parsed long-lived private keys may remain. |
| `net/tls` | Clears the owned PEM key file buffer, abandoned/retried and consumed client key shares, server ephemeral ECDH keys, component hybrid secrets and combined shared secret, replaced schedule secrets, Finished key, handshake secrets at handshake exit, raw AEAD key and old traffic secret/IV on KeyUpdate. Clears the internal plaintext record buffer after sealing or invalid decryption. | Each half-connection owns its current traffic secret, IV and AEAD, including its key schedule. The current connection state and old AEAD objects can remain in the GC after closure or rekeying. Certificate keys shared by configuration remain live. Received plaintext belongs to connection/user buffers. |

Current erasure targets buffers with clear ownership. In particular, connection
termination can race with active reads and writes. The current AEAD and traffic
keys remain reachable until the relevant connection state is released; clearing
that state during concurrent I/O requires a separate lifetime protocol. Key
constructors copy their inputs, and erasing the constructed key does not erase
caller-supplied or independently exported copies.
