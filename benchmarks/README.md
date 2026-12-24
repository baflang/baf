# Benchmarks

Build Baf, then run `benchmarks/run.sh` from the repository root. Cross-language runs also need Go, Cargo, Rust, and Python 3. Set `BAF_BIN` to use a specific Baf compiler and `BAF_STD_DIR` to select its standard library (defaults to this checkout). Use `--only` to select individual workloads and `--help` for the full set of options.

Each Baf workload is a standalone `main.baf` program. Run package tests in `*.test.baf` files with `baf test`.

## Compilation

The compilation tables compare normal development builds (`baf build --debug` and Cargo's `dev` profile) and release builds (`baf build --optimized` and Cargo's `release` profile with `-C target-cpu=native`). Go uses its ordinary optimized `go build` command for both workflows, so the same Go measurement appears in both column groups. Execution measurements use the original release executables.

Each profile reports the median of three independent samples by default. Every sample runs an original cold build, an unchanged warm build, and then an edited warm build in an isolated cache, recreating the final executable each time.

- **Cold cache:** build from an empty artifact cache. Baf uses a new `BAF_CACHE_DIR`, Go a new `GOCACHE`, and Cargo new target and build directories. No previous application or dependency compilation artifacts are available. Downloaded dependency sources and the artifacts shipped with each toolchain are available, and downloading is excluded from timing.
- **Unchanged source, warm cache:** repeat the original build with its populated cache. Only the final executable is removed, so each compiler must reproduce it using its normal cache behavior. The runner verifies that its bytes match the cold executable.
- **Edited source, warm cache:** rebuild after adding a small, observable print statement to `main` in a temporary source copy, with all previously generated artifacts available. This measures incremental recompilation and dependency reuse after a real semantic edit. The edited executable is only used for compilation measurement.

Go caches package and build outputs. Cargo caches artifacts for both profiles and enables compiler incremental compilation in its development profile. Baf currently caches complete compiled objects, so the source edit invalidates its cached build. Rust dependencies are enabled only for workloads that require them. External Go build caches and Rust compiler wrappers are disabled for the measurements. See [Go build caching](https://pkg.go.dev/cmd/go#hdr-Build_and_test_caching), [Cargo build cache](https://doc.rust-lang.org/cargo/reference/build-cache.html), and [Cargo profiles](https://doc.rust-lang.org/cargo/reference/profiles.html).

Use `--compile-only` to produce all compilation tables without running programs, or `--baf-only` to measure only Baf when working on the compiler. Cold builds of dependencies can take substantially longer than warm builds. Adjust `--compile-runs` to control the number of samples.

```sh
benchmarks/run.sh --compile-only --only matmul,json --compile-runs 3
benchmarks/run.sh --baf-only
```

## Execution

`Execution Time per Run` summarizes elapsed times for program benchmarks across `--runs`. `Sample Latency` compares the median and tail for the unit of work shown in the `Sample` column, such as a batch or a JSON round trip. The runner calculates both statistics within each program run and reports the median of each across runs.

Each program benchmark's `tail` column uses nearest-rank p99.9 when each contributing sample set has at least 1,000 observations, or `max` when any set has fewer observations. With the default five runs, the execution-time tail is the slowest run. In `Sample Latency`, `max` is the median of the per-run maxima.

The comparison tables show a `Geomean vs. best` footer. Each measurement is divided by the smallest value for that metric in its row. For `HTTP Requests/s`, the largest value is divided by each language's value. The runner takes the geometric mean separately for each metric, with equal weight for each row and `1.00×` as the best per-row baseline. `n` counts rows with positive measurements in every column for that metric. In color output, the best and worst values appear in green and red. A winner at least twice as good as the runner-up or a loser at least twice as bad as the next-to-last value also appears in bold.

## Task scheduling and allocation

```sh
benchmarks/run.sh --only task_runtime,gc_alloc
```

The runner measures each case on one logical CPU and again on up to four, using the same Linux CPU affinity for all three languages. Baf's scheduler takes its CPU budget from that affinity. The runner checks the work count, sample count, and checksum on every run and across CPU counts.

- **`task_runtime` spawn** starts and joins 128 batches of 1,024 short tasks. Each task computes one value for the checksum. The batch latency covers task submission through result collection. Baf uses `spawn` and `sync.WaitGroup`, Go uses goroutines and `sync.WaitGroup`, and Rust uses Tokio tasks and join handles.
- **`task_runtime` idle** spawns the same 131,072 tasks in 128 batches of 1,024, but every task first parks until all have started, so they are all alive at once, as with one task per idle connection. The batch latency covers spawning the batch, including creating each task's stack, and the execution time includes the release and join. Peak RSS shows the memory each parked task holds. Go goroutines start with a 2 KiB stack and Tokio tasks are stackless futures. Each Baf task holds at least one 4 KiB stack page plus about 4 KiB of page tables, which RSS does not count, and two kernel memory mappings. Under Linux's common default `vm.max_map_count` of 65,530, Baf cannot create all of these tasks. See [Segmented task stacks](../ROADMAP.md) in the roadmap.
- **`task_runtime` mutex** starts four tasks together and runs them against one counter under a mutex. Each task times 512 batches of 512 lock, update, and unlock operations. The workload stays fixed across CPU counts. Rust uses the standard library mutex inside Tokio tasks.
- **`gc_alloc`** keeps 16,384 eight-node chains alive across 256 allocation batches. Each batch creates 512 more chains and 32 buffers alternating between 16 and 64 KiB. It writes and reads one byte per 4 KiB of buffer. The live set and batches are divided among one allocation worker per selected logical CPU. Execution timing starts after the live set is built and ends after workers finish, including the final live-set checksum. Baf and Go reclaim memory through garbage collection, while Rust uses `Box` and `Vec` with scoped threads and ownership-based cleanup.

## GC pauses on large live heaps

`gc_alloc` measures allocation throughput and batch latency with about 2 MiB of live node payload. Select `gc_pause` explicitly to see the **GC Pauses per Cycle** report. It compares Baf and Go side by side for graph and byte-buffer heaps, with one table per target size (16 and 256 MiB by default). Each run measures five automatic collections with the same affinity on up to four available CPUs on Linux. Go's `GOMAXPROCS` matches that CPU count. The table reports the median of the run medians, the largest pause and timer delay across all runs, and the median peak RSS. Highlighting compares the runtimes within each heap shape.

Each pause sample is the total time tasks were stopped for one completed GC cycle. Go's pause history sums the stop-the-world phases in each cycle. The runtimes use their own collection thresholds, so they can allocate different amounts of garbage before completing the five cycles. The timer measures the application-visible scheduling delay. [Go pause accounting](https://pkg.go.dev/runtime#MemStats)

```sh
benchmarks/run.sh --only gc_pause
benchmarks/run.sh --only gc_pause --gc-pause-mib 2048
```

Repeat `--gc-pause-mib` to compare several target heap sizes. Go is required for this report. Run either program directly for additional heap shapes, forced collections, or mutations. The arguments are the heap shape, a target size in MiB, an optional collection count (default 5), and an optional mode (default `auto`). Use the same CPU affinity and mode for comparisons. The Baf program also reports timing for individual GC phases.

```sh
BAF_STD_DIR=$PWD/std build/baf build --optimized benchmarks/gc_pause/main.baf -o build/gc_pause
build/gc_pause graph 16 3
build/gc_pause graph 2048 5
build/gc_pause bytes 2048 5
build/gc_pause graph 2048 5 mutate
build/gc_pause pointers 2048 5 forced
```

The `graph` shape keeps separately allocated binary-tree nodes alive. The `bytes` shape keeps 1 MiB byte buffers alive and writes one byte per page so the backing pages are resident. The `pointers` shape keeps one wide pointer array alive. Each shape verifies its live heap afterward. After a warm-up collection, `auto` churns short-lived buffers at the runtime's normal threshold. `mutate` also replaces subtrees in the retained graph. `forced` explicitly collects the retained heap without generating garbage. A separate task measures wakeup lateness from a 1 ms sleep in all three modes.

The output includes live bytes and object count after warm-up, individual phase timings, actual marking workers, and pause median and maximum. Marking runs alongside tasks, so `mark_ns` is elapsed time rather than part of `pause_ns`. A large automatic collection can sweep spans and large objects lazily after tasks resume. `lazy_sweep_spans` and `lazy_sweep_large_objects` report that backlog, and `retired_bytes` counts detached mappings awaiting release when the pause ends. The timer probe measures task scheduling delay, including OS noise. The elapsed time includes allocation and reclamation work during the measurement. `churn_bytes` counts buffer allocations. Budget for roughly two and a half times the live heap size plus runtime overhead in RAM.

## Map churn and JSON

```sh
benchmarks/run.sh --only hashmap_churn,json
```

The runner pins all three languages to one logical CPU on Linux and reports runtime measurements as medians across `--runs`. It verifies each case's checksum, work count, and sample count across languages and runs.

- **`hashmap_churn`** keeps an integer map at 40,000 entries after a prefill outside the timed window. Each of 8,192 batches deletes, inserts, and looks up 128 keys. The `reuse` case reinserts each deleted key, and `rotate` inserts a fresh key on every replacement.
- **`json`** performs 20,000 round trips on one payload containing nested records with 1, 8, and 64 fields. Each round trip encodes the payload, then decodes those bytes for the next iteration. The payload includes escaped strings, booleans, `f32` and `f64`, every signed and unsigned integer width from 8 to 64 bits, nested objects, and arrays of objects, integers, and strings. Each implementation checks the final payload against the original JSON fixture outside the timed window. Baf uses `encoding/json`, Go uses `encoding/json/v2`, and Rust uses `serde_json`.

## Compression

```sh
benchmarks/run.sh --only compression
```

`compression` compresses and decompresses one 256 KiB payload, half source code and half JSON log lines, in each sample. The cases are deflate, gzip, zlib, and zstd, with compression and decompression measured separately on one logical CPU. Deflate, gzip, and zlib use level 6 and zstd uses level 3, with checksums. An additional table reports the compressed size, since encoders trade size for speed.

All programs decompress the same files, which were made with zlib and libzstd and are in [compression/](compression) with the script that wrote them. Each program checks that its own output decompresses to the payload, outside the timed samples. Encoders and decoders are reused between samples, except those of `flate2`.

Baf uses its `compress` packages. Go uses its standard library, and [klauspost/compress](https://github.com/klauspost/compress) for zstd. Rust uses `flate2` with its default backend, and the system's libzstd, the C reference implementation, for zstd. The Rust program therefore needs the libzstd development files, such as `libzstd-dev` on Debian and Ubuntu.

The package benchmarks cover more sizes and levels:

```sh
BAF_STD_DIR=$PWD/std build/baf bench std/compress
```

## Regular expressions

```sh
benchmarks/run.sh --only regexp
```

The `logs` case processes a batch of eight log lines in each sample,
including UTF-8 paths, missing fields, and lines that fail to match. The batch
identifies health checks, extracts request fields, finds all diagnostic codes,
splits metadata fields, and redacts token and session values with a
capture-based replacement.

The `scan` case searches one 23 KB log document in each sample. It finds all
email addresses and IPv4 addresses, checks for error words that never occur
with a case-insensitive pattern, and extracts captures from the final line.
None of these patterns begins with a literal, so start-byte filters skip
little of the document.

Patterns are compiled once before sampling. The runner compares Baf's
`regexp`, Go's `regexp`, and Rust's `regex` and verifies the checksum, line
count, and sample count across all three.

## Sorting

```sh
benchmarks/run.sh --only sort
BAF_STD_DIR=$PWD/std build/baf bench std/slices
```

The comparison times in-place comparator sorts on one logical CPU. Baf uses
`slices.sort_func`, Go uses `slices.SortFunc`, and Rust uses `sort_unstable_by`.
Cases include 1,024 and 32,768 random `u64` keys, sorted keys, reverse order,
four adjacent inversions, eight distinct keys, and 24-byte records with unique
random keys. All three programs generate the same inputs and verify sorted
order and a result checksum. Input setup and verification are outside each
timed sample.

The Baf package benchmarks also report allocations. They include restoring the
input into a reused work buffer in each operation.

## Sustained HTTP

```sh
benchmarks/run.sh --only http_sustained
```

The standard suite runs `http_sustained` with 16, 2,048, and 10,000 concurrent clients. Each language gets one 10-second measurement at each client count, for 90 seconds of measurement plus builds, server startup, connection setup, and draining. The 10,000-client case holds one server task, goroutine, or Tokio task per connection, so per-connection memory and scheduling under many connections show up in its RSS and tail latency. The load generator needs an open-file limit above 10,000.

Each case starts a fresh server on IPv4 loopback. The load generator opens one HTTP/1.1 keep-alive connection per client and verifies a JSON `GET /` on every connection before measurement. It also checks the `404` and `405` responses. Each client sends its next request after reading and verifying the previous response. The servers use Baf's `net/http`, Go's `net/http`, and Rust's Hyper with Tokio. On Linux with at least two available logical CPUs, the server and load generator use disjoint sets of up to four logical CPUs each.

The tables report verified responses completed per second, median and nearest-rank p99.9 request latency, and peak server RSS for the whole run. The load generator drains outstanding requests after the window. Throughput and latency count responses verified within the window. A connection or response error fails the case.

## Idle-connection HTTP

```sh
benchmarks/run.sh --only http_idle
```

`http_idle` holds many mostly idle keep-alive connections and sends a fixed total of 10,000 requests per second across them, with 10,000 and then 100,000 connections. It is opt-in because it takes several minutes. Each connection sends one request every `connections / rate` seconds, which is every 10 s at 100,000 connections. The send times are staggered so that requests arrive evenly. The load is open loop: a slow response does not postpone later sends. Latency runs from each request's scheduled send time, so client delay and server stalls count against the request instead of being hidden (coordinated omission). Each language gets one 30-second window per connection count. The case uses the same servers, CPU split, and response checks as `http_sustained`.

The latency table reports median, p99, and nearest-rank p99.9. The memory table reports the server's RSS growth per connection, from before the first connection to after all connections are open and verified. It also reports RSS at that point and peak RSS for the whole run. Kernel socket memory is not part of RSS. The load-check table should show about 10,000 requests per second for every server. It also shows the load generator's own p99.9 send lag: how late it sent requests relative to their schedule. A large lag means the client, not the server, is limiting the tail. The load generator disables its garbage collector during the window, up to a 4 GiB heap, because its collections otherwise delay sends by tens of milliseconds at 100,000 connections.

On loopback, one source address reaches one server port through only about 28,000 ephemeral ports. On Linux the load generator therefore spreads connections over the source addresses 127.0.0.1, 127.0.0.2, and so on, 20,000 per address. It sets `IP_BIND_ADDRESS_NO_PORT` so that later runs can reuse ports that are still in `TIME_WAIT`. The runner raises its soft open-file limit for the servers and fails if the hard limit is below about 104,000.

A host firewall usually tracks loopback connections in netfilter's connection table, whose size is `net.netfilter.nf_conntrack_max`. When the table is full, the kernel drops new connection attempts, and the load generator reports connect timeouts. The load generator closes its connections with a reset so that their entries expire within seconds. Before each case, the runner also waits until the table has room for that case's connections. It fails if the table is smaller than about 1.1 times the connection count.
