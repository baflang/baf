# Issues & Roadmap Gaps

## Runtime & Memory Safety
- [x] Replace unseeded `fnv1a` and `mix64` in `runtime/src/map.cpp` with per-process/per-map randomized hashing to prevent HashDoS $O(n^2)$ collisions on untrusted keys.
- [ ] Replace or augment fixed 128 KiB task stacks (`kTaskStackBytes` in `runtime/src/tasks.cpp`) with growable stacks or safe overflow diagnostics instead of `SIGSEGV` on the 4 KiB guard page.
- [ ] Evolve stop-the-world mark-and-sweep GC (`runtime/src/gc.cpp`, `runtime/src/gc_collect.cpp`) toward concurrent marking or generational collection so tail latencies scale to multi-gigabyte live heaps.
- [ ] Add data-race detection (e.g., `-race` instrumentation or TSan integration) or compile-time thread-safety guarantees for shared mutable state across tasks.

## Compiler & Language Semantics
- [x] Add runtime nil-pointer dereference checks, integer division/modulo-by-zero checks, and shift-width guards in `compiler/src/codegen/llvm_expressions.cpp` instead of emitting raw LLVM UB.
- [x] Fix `any` and interface equality (`==`) in `compiler/src/codegen/llvm_expressions.cpp` so boxed value types compare by value rather than by heap-box pointer identity.
- [ ] Emit DWARF debug info in LLVM codegen (`compiler/src/codegen/`) and symbolized stack traces on `panic`.
- [ ] Implement typed channels and `select` integrated with the M:N task scheduler.
- [ ] Support user-defined variadic functions beyond `intrinsic fn`.
- [ ] Add incremental / per-package compilation caching rather than recompiling and optimizing the entire program as one LLVM module in `compiler/src/codegen/llvm_codegen.cpp`.

## Networking & TLS
- [x] Remove the embedded Go helper (`memfd_create` + `clone` + `execveat`). This also dropped `http.Client`, `net.dial_tls`, and `net.TLSConfig`; `net.lookup_ip` now reads `/etc/hosts`.
- [ ] Add native DNS resolution (UDP/TCP queries using `/etc/resolv.conf`) to `std/net/resolve.baf`.
- [ ] Add native TLS (crypto primitives, X.509 verification, TLS 1.3 client) and restore `http.Client` with `https` support.
- [ ] Add connection pooling / keep-alive reuse to the restored `http.Client`.
- [ ] Add TLS server support (`https`) and HTTP/2 support to `std/net/http/http.baf` (currently plaintext HTTP/1.x only).

## Portability & Ecosystem Interop
- [ ] Design a C FFI story and optional libc / dynamic-linking mode alongside freestanding `-static` builds (`compiler/src/driver/driver.cpp`, `runtime/CMakeLists.txt`) so existing C/system libraries can be linked.
- [ ] Add non-Linux target support (`darwin` and `windows` backends and runtime OS abstractions beyond Linux syscalls/`epoll`/`futex`/`clone` in `compiler/src/codegen/llvm_codegen.cpp` and `runtime/`).

## Standard Library
- [ ] Expand `std/crypto/` beyond `crypto/rand` with hashing (SHA-256/512), HMAC, AEAD ciphers, signatures, and X.509/TLS primitives.
- [ ] Add missing core packages: `regexp`, `encoding/base64`, `encoding/hex`, `encoding/csv`, `compress/gzip`, structured `log`, and `database/sql` interfaces.

## Package Management & Tooling
- [ ] Add a `baf.lock` lockfile pinning Git tag/branch dependencies to exact commit hashes, plus SemVer and transitive dependency conflict resolution in `compiler/src/driver/project.cpp`.
- [ ] Add a canonical source formatter (`baf fmt`) and static lint checks to the CLI (`compiler/src/main.cpp`).
- [ ] Replace the ad-hoc `baf check --overlay --hover-info` integration (`vscode-extension/`) with a full LSP server supporting go-to-definition, find-references, rename, and auto-imports.
