# Tests

`baf test` in the repository root runs every test, as many packages at a time
as there are CPUs. CI runs the same (`.github/workflows/test.yml`).

```sh
./compiler/build.sh
./build/baf test
```

| Package                   | What it covers                                                            |
|---------------------------|---------------------------------------------------------------------------|
| `compiler/...`            | the lexer, parser, type checker, code generation, optimizer, backends, linker and manifests |
| `std/...`                 | the standard library and the runtime                                      |
| `tests/std_profiles`      | the standard library again, in the profile that `baf test` was not run in |
| `tests/compile_errors`    | programs that must fail to compile, and the errors they report            |
| `tests/programs`          | programs in both build profiles, compared with their expected output      |
| `tests/embed`             | `std/embed`, with files next to it to embed                               |
| `tests/cli/...`           | panics on stderr, exit statuses, and the `baf` command                    |

Name a directory to run only the tests in it, such as `./build/baf test
tests/cli`. Tests that run the compiler use the one that built them, whose path
is in the environment variable `BAF`; `BAF_PROFILE` is `debug` or `optimized`.
`tests/harness` has their common functions.

`tests/cli/web` builds the programs of `tests/programs` again with `--target web`
and runs them in Node. It needs Node 25 or later and is skipped without it.
Stripped programs are only for browsers, so `tests/harness/browser.mjs` stands in for one there.
`tools/fuzz_compiler.py --web` compares random programs in Node with C.

## Standard library tests

A `*.test.baf` file next to a package's source holds its tests, and
`baf test std` finds them all; there is no list to update. Run one package
with `./build/baf test std/strings`.

### Constant-time cryptography

`tests/std_profiles` sets `BAF_CONSTANT_TIME=1` for the optimized standard
library, unless the variable is set already. That runs the checks where it can:
cloud VMs often lack hardware performance counters, and `insncount` prints a
one-time notice to stderr whenever it skips checks, so skips are never silent.
On a release or developer host that has the counters, require the checks with:

```sh
BAF_CONSTANT_TIME=required ./build/baf test -O std/crypto
```

Invalid values of `BAF_CONSTANT_TIME` fail immediately. The allocation-heavy checks isolate runs in child-process heap snapshots and
compare fixed-size input classes. See the [secret arithmetic and storage
review](../design/crypto-secrets.md) for the covered paths, measurement limits
and buffer-clearing inventory. The CLI codegen test checks that secret masks
and clearing survive optimization regardless of performance-counter access.

### Fuzzing

`t.fuzz(seeds, target)` ([std/testing/fuzz.baf](../std/testing/fuzz.baf))
runs a target on every prefix of each seed and on 2000 mutations of them,
deterministically, so it runs in every `baf test`. A panic prints the input
in hex after its stack trace. The parsers that face the network have
targets: `std/net/tls/fuzz.test.baf`, `std/net/http/fuzz.test.baf`,
`std/crypto/x509/fuzz.test.baf`, `std/net/dnsmsg_fuzz.test.baf` and `std/net/smtp/smtp.test.baf`. So do
those of files from others: `std/compress/flate`, `std/compress/zstd`,
`std/archive/tar`, `std/archive/zip`, `std/image/png` and `std/image/jpeg`. For a longer search, raise the count and
change the seed:

```sh
BAF_FUZZ_ITERATIONS=200000 BAF_FUZZ_SEED=7 ./build/baf test -O std/net/tls
```

### Wycheproof vectors

The `wycheproof*.test.baf` files in `std/crypto` hold the vectors of
[C2SP/wycheproof](https://github.com/C2SP/wycheproof) for every algorithm there
that it covers. The `tools/gen_wycheproof*` scripts write them, and their
headers say what to download and which cases are left out for size;
[tools/gen_wycheproof.py](../tools/gen_wycheproof.py) takes `--all` for a
one-off run of every case.

### X.509 conformance

Run the independent [x509-limbo](https://github.com/C2SP/x509-limbo) certificate
path validation suite with the native Baf verifier:

```sh
python3 tools/x509_limbo.py
python3 tools/x509_limbo.py 'rfc9881::*' 'pathlen::*' --debug
python3 tools/x509_limbo.py --baseline tools/x509_limbo_expected.json
```

The driver downloads a pinned, SHA-256-checked corpus into `build/x509-limbo/`
on the first run. An existing copy of that corpus can be supplied with
`--vectors`. The Baf harness validates each peer certificate using only the
roots, intermediates, identity, usages, optional maximum chain depth and time supplied by the case. It runs
in the optimized profile by default. For cases that omit validation time, it
uses the current time or the timestamp passed with `--at` (for example,
`--at 2026-12-20T00:00:00+00:00`).

The report includes matched cases, unexpected successes and failures, and
skips with reasons. The default full JSON report is
`build/x509-limbo/results.json` (`--report` overrides it). The command exits
nonzero if any verdict differs from the corpus. Unsupported test options such
as CRLs, per-case signature algorithm constraints, and
unsupported client name forms are skipped. Client email cases check the
expected literal RFC 822 SANs and run the native path and name-constraint
checks against all names in the certificate. Cases with unimplemented
certificate features still run to expose validation gaps. Some cases
express mutually exclusive RFC 5280 and Web PKI policies, and others test CA
issuance requirements. Interpret their results against Baf's intended trust
policy. The checked-in X.509 and TLS regression cases run in normal CI without
downloading the corpus.

The compatibility policy follows RFC 5280 path validation and RFC 9525
service identity checking, including private trust stores. The remaining
verdict differences in the pinned corpus are recorded here. The driver
continues to report the original expected and actual results.

The CI invocation uses `tools/x509_limbo_expected.json` and checks all 9,810
cases. The baseline fixes the fallback time at 2026-12-20 00:00 UTC and
records each of the 35 reviewed verdict differences and 22 CRL skips with
its reason. Every other case must match the upstream verdict. An added,
removed or changed outcome makes the checked run fail, including a change
that would agree with the upstream verdict. Update individual entries
after reviewing the policy or implementation change. The raw invocation
above still reports and fails on verdict differences from the corpus.

| Cases | Compatibility decision |
| --- | --- |
| `rfc5280::aki::*` (4 differences), `rfc5280::ski::*` (2), `webpki::aki::*` (3) | Missing or nonconforming identifiers are issuance-profile errors. Issuer names, available key identifiers and cryptographic signatures still govern path building. |
| `rfc5280::root-*-basic-constraints` (2) | An explicitly trusted anchor supplies a key and name. Intermediates must have CA basic constraints and permitted key usage. |
| `rfc5280::serial::*` (2) | Accept nonnegative DER integers, including zero and serials longer than 20 octets, subject to the certificate size limit. RFC 5280 §4.1.2.2 permits relying-party compatibility with nonconforming issuers. |
| `rfc5280::nc::permitted-dns-match-noncritical` (1) | Enforce the name constraints regardless of criticality, as required for compatibility with the conflicting Web PKI case. |
| `rfc5280::validity::notafter-fractional` (1) | Compare exact instants. A certificate expires immediately after its encoded `notAfter`, including fractions of that second. |
| `webpki::cn::*` (9), `webpki::san::san-critical-with-nonempty-subject` (1) | Service identity uses DNS and IP SANs exclusively. The Web PKI CN encoding and SAN criticality requirements govern CA issuance. An empty subject still requires a critical SAN. |
| `webpki::eku::*` (4), `webpki::ee-basicconstraints-ca`, `webpki::ca-as-leaf` (2) | Apply EKU restrictions when present and allow a CA as the target of a generic certification path, as RFC 5280 permits. TLS additionally requires a key that permits signing. |
| `webpki::forbidden-rsa*not-divisible-by-8*` (2) | Enforce RSA's supported key size range and key validity, including a 2048-bit minimum. The modulus bit-length multiple-of-eight rule is a CA issuance requirement. |
| `webpki::san::public-suffix*-wildcard-san` (2) | Match one leftmost wildcard label. Public-suffix policy requires a maintained suffix list and is outside RFC 9525's service identity algorithm. |

Certificate policy processing handles certificate policy OIDs, mappings,
explicit-policy requirements and inhibition of mappings or `anyPolicy`,
with the unconstrained initial policy set. It tracks reachable policies
with bounded sets instead of building exponential policy trees. Callers
can also independently restrict certificate signature and trust anchor key
algorithms through `VerifyOptions`. See [RFC 5280](https://www.rfc-editor.org/rfc/rfc5280.html),
[RFC 9618](https://www.rfc-editor.org/rfc/rfc9618.html),
[RFC 9525](https://www.rfc-editor.org/rfc/rfc9525.html) and the
[CA/Browser Forum Baseline Requirements](https://cabforum.org/working-groups/server/baseline-requirements/requirements/).

### BoGo TLS conformance

Run BoringSSL's pinned BoGo runner against the native `net/tls` shim. It
requires the Baf compiler and Go, and downloads a checksum-pinned Go module.

```sh
python3 tools/tls_bogo.py
python3 tools/tls_bogo.py 'HelloRetryRequest*TLS13' 'BadFinished-*-TLS13'
python3 tools/tls_bogo.py --baseline tools/bogo_expected.json
```

By default the whole corpus runs, because many cases that negotiate TLS 1.3
do not say so in their names. Test-name globs select a part of it.

The shim connects over loopback, sends the runner's connection ID,
performs the handshake in the requested TLS role and echoes application
bytes XORed with `0xff`. It checks requested connection state, and uses
the runner's test trust roots when peer verification is requested.
The shim owns its TCP socket and briefly drains it after TLS returns a
failure, so the runner can finish writing a malformed flight and observe
the alert. Real TCP teardown is exercised by the standard TLS lifecycle
tests.

The baseline is 431 passes, no failures and 1,425 skips. With `--baseline`,
the full strict run must match every test name and verdict in
`tools/bogo_expected.json`. The file lists passing cases and groups skipped
cases by the first unsupported shim option or feature observed in a
diagnostic run. A case can have further blockers. Changes to coverage or
verdicts require an explicit baseline update. JSON results and the runner's
textual diagnostics are written under `build/bogo/`.

Skips are cases that need an option the shim does not implement. Most are
for features this stack does not have, such as resumption, early data, OCSP
stapling or asynchronous callbacks. Remaining coverage gaps for supported
features include issuer-aware client certificate selection and inspecting
more of the peer's negotiated handshake state. The shim now exercises
explicit initial key shares, including an empty list, and compares every
certificate in an expected peer chain in order.
`DisabledTests` in `tools/bogo_config.json` leaves out further cases, each
with its reason, of three kinds:

- cases for unsupported protocol versions, features and extensions;
- cases in which the runner itself negotiates only TLS 1.2 or earlier;
- reasons that start with "Deliberate:", where Baf follows RFC 8446 or a
  policy of its own and BoringSSL does otherwise.

`--include-disabled` runs these too. `ErrorMap` maps BoringSSL's error
reasons to Baf's, which are checked along with the peer's alerts;
`--loose-errors` skips the reasons for diagnostic runs. The runner checks
which certificate the shim presents, so the shim ignores
`-expect-selected-credential`.

### Conformance in CI

The `tls-conformance` job in [test.yml](../.github/workflows/test.yml) builds
Baf on Alpine Linux and runs both full baseline checks on
pushes to `master` or `main`, pull requests and manual workflow runs. The
job uploads the two JSON results and BoGo's log as the `tls-conformance`
artifact, including on failure. Run `python3 tools/test_conformance.py` for
the baseline comparison tests without downloading either corpus.

### TLS connection lifecycle

The TLS package's normal tests include `lifecycle.test.baf`. The suite
checks that failed handshakes, fatal alerts and partial writes close the
transport once; deadlines and canceled tasks return promptly; interrupted
reads resume from partial records; and reads can process KeyUpdates while
a writer is stalled. Loopback tests interrupt blocked I/O with a close or a
peer's fatal alert. The stress test runs 120 connections across eight
workers, exercising verified bidirectional transfers, malformed and
canceled handshakes and concurrent closures, and compares the process's
open file descriptor count before and after.

```sh
./build/baf test std/net/tls --debug
./build/baf test std/net/tls -O
```

To check the same code under constant concurrent collection and full mark
verification, run any of these with `BAF_GC_VERIFY=1` in the environment.

## Compile errors

Each file under `tests/errors/<topic>/` is a program that `baf check` must
reject. The line that should fail ends with the error it expects:

```baf
fn main() void { c := ''; _ = c } // error: empty character literal
```

The text must be contained in the message the compiler reports on that line.
A line with several errors repeats the comment
(`// error: <a> // error: <b>`), and an error reported in another file is
expected by a line `// error elsewhere: <text>`. Every reported error must be
annotated and every annotation matched, so a case cannot pass by failing for
some other reason.

Cases are not formatted with `baf fmt`: many do not parse, and moving a
line would move its annotation. `tools/check_format.sh`, which CI runs, leaves
them out. Packages that cases import live in
`tests/errors/lib/` and are imported as `"errors_test/lib/<name>"`. Run some
cases with `BAF_TEST_CASES=try_or/ ./build/baf test tests/compile_errors`, which
selects those whose paths contain the text.

## Programs

A program in `tests/e2e/` with a golden file next to it runs in debug and
optimized builds, and must exit 0 and print exactly that file. `foo.baf`, or
a package directory `foo/`, goes with `foo.out`; when the two builds print
different things, `foo.debug.out` and `foo.optimized.out` hold each. A comment
in the program (a package's `main.baf`) changes how it runs:

- `// e2e: unordered` compares the lines after sorting them, for programs
  whose tasks print concurrently.
- `// e2e: cpus <n>` skips the program on a machine with fewer CPUs.

To add one, write the program and its `.out` file; there is no list to
update. Run some with `BAF_TEST_CASES=maps ./build/baf test tests/programs`.

## Command tests

`tests/cli/` holds one package per topic for what a golden file cannot check:
panic messages and stack traces on stderr, stack overflow, exit statuses, and
the `baf` command itself.

| Package        | Covers                                                                              |
|----------------|-------------------------------------------------------------------------------------|
| `panics`       | panic messages and traces, stack overflow, a failing `main`, safety checks          |
| `test_bench`   | `baf test` and `baf bench`: discovery, failures, signatures, allocations            |
| `codegen`      | build profiles, `--emit-ir`, escape reports, stripping, static binaries, `std/hint` |
| `packages`     | manifests, directory packages, target-specific files, imports, Git dependencies     |
| `object_cache` | the compiled object cache and its invalidation                                      |
| `install`      | installed layouts finding their `std`                                               |
| `gc_config`    | `[gc]` in `baf.toml`, its environment overrides, the footprint report               |
| `net`          | the DNS stub resolver without tasks, `ServeMux` errors                              |
| `editor`       | unsaved-buffer overlays, escape hints, hover                                        |
| `new`          | `baf new`                                                                           |
| `run_args`     | arguments and environment of built programs and `baf run`                           |
| `showcase`     | the homepage examples in `docs/showcase`                                            |
| `warnings`     | warnings about unused variables                                                     |

The programs that a package compiles are in its `testdata` directory, a project
named `baf_e2e`. `harness.project` copies it to a temporary directory for a
test, and `harness.checkout` is the repository itself.

## Random programs

[tools/fuzz_compiler.py](../tools/fuzz_compiler.py) looks for programs that Baf
compiles wrongly. Each seed makes one random program in Baf and in C with the
same meaning, and the debug and optimized builds have to print the same as C.
It needs Python and Clang or GCC with C++, whose lambdas and templates stand in for
closures and maps. CI checks the first 300 seeds.
After a change to the optimizer or a backend, search further:

```sh
python3 tools/fuzz_compiler.py --seed 1000000 --count 100000 --seconds 600 --cpu generic --cpu x86-64-v3
BAF_TARGET=aarch64-unknown-linux-gnu python3 tools/fuzz_compiler.py --seed 2000000 --count 2000
```

Programs that fail are kept in `build/fuzz/<seed>/`. `--reduce <seed>` makes one
smaller; use the same `--cpu`, `--cc` and `BAF_TARGET`, and `--seconds` for more time
than 50 seconds. Add what is left to `tests/e2e/` along with the fix.

C is only a second opinion. [SPEC.md](../SPEC.md) decides what a program means, and
IEEE 754 for floating-point numbers. Never change Baf to be like C. A difference can
also be a mistake of the generator, which has to spell out in C what Baf does wherever
C leaves it undefined or does otherwise, such as for overflow and long shifts. Or it
is a bug of the C compiler: GCC and Clang both have some with signed zeros and NaNs, so
compare with the other one through `--cc`. What Baf does not define, such as converting
a floating-point number that is out of range to an integer, the programs avoid. NaNs
all count as the same.

The programs have integers and floating-point numbers of every size, strings, structs
with arrays and other structs in them, enums with and without payloads, pointers to
structs, slices, maps, closures, package variables, conversions, branches, switches,
loops and calls. They have no interfaces, generics, errors, `defer` or tasks.

The programs do not depend on the order of a map's entries, and do not add keys to a
map in a range loop over it, as SPEC.md does not define what happens. They also have at
most one call with side effects in an expression, since C leaves the order of calls
open. `tests/e2e/evaluation_order.baf` and `tests/e2e/loop_rules.baf` check those rules
of Baf instead.

## Installation

`tools/quick_start.py` reads the Quick Start from [baflang.dev](https://baflang.dev)
and prints a script that runs its commands. The [install workflow](../.github/workflows/install.yml)
runs it in clean containers of Alpine, Debian, Fedora and Ubuntu, on x86-64 and
ARM64, each time the site is deployed (which follows every release) and once a
week. A pull request that changes `install.sh` runs it with that installer.

## Another architecture

`BAF_TARGET=aarch64-unknown-linux-gnu ./build/baf test std` builds the tests
for AArch64 and runs them through qemu's user-mode emulation, if the kernel has
it registered.
