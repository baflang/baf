# Baf Standard Library (`std/`)

The Baf standard library is written in Baf (bridging to `runtime/` via `extern func` where OS/GC primitives are required).

## Formatting

`fmt` provides `print`, `println`, `printf`, and `sprintf`.
`fmt.sprintf(format, args...)` returns a `str` using the same format verbs,
flags, width, and precision as `fmt.printf`. Literal formats are checked at
compile time.

## Slices and string comparison

- `slices.contains(items, value)` checks membership using `==`.
- `slices.clone(items)` makes a shallow copy of the slice elements.
- `slices.map(items, transform)` transforms the elements into a new slice.
- `slices.filter(items, keep)` copies the matching elements in their input order.
- `slices.sort_func(items, compare)` sorts in place. The comparator returns a
  negative number, zero, or a positive number according to the order of its
  arguments. The sort is unstable, uses no heap scratch space, and makes at
  most O(n log n) comparisons.

The copy and transform helpers preserve nil slices. `strings.compare(a, b)`
orders strings lexicographically by unsigned bytes and returns `-1`, `0`, or `1`.
Pass it to `slices.sort_func` to sort a `[]str`.

## Math and secure randomness

`math` provides `f64` constants `pi` and `e`, `abs`, `sqrt`, `trunc`,
`floor`, `ceil`, `round`, and the predicates `is_nan`, `is_inf`, and `is_finite`.
`round` rounds ties away from zero. `trunc`, `floor`, `ceil`, and `round`
preserve the sign of zero results.

`crypto/rand` provides `rand.fill(buf)` for cryptographically secure random
bytes from Linux `getrandom`. It succeeds after filling the entire buffer. On
error, discard the buffer contents. Empty buffers succeed immediately.

## Networking

`net` provides Linux TCP listeners and connections. Use `tcp4` for IPv4
or `tcp6` for IPv6. `tcp` accepts either family when dialing or when given a
literal address. A listener address such as `:8080` binds all IPv4 interfaces.
Use port 0 to let the OS assign a port, then read it with `listener.addr()`.
`net.dial` resolves hostnames, and `net.lookup_ip` returns the resolved addresses.

`net/url` parses URLs and handles percent escaping and repeated query
parameters. The HTTP server exposes decoded query parameters through
`r.url.query()`.

`http.get`, `http.post`, and `http.Client.do` send HTTP/1.x requests over TCP or
TLS. Close `response.body` when finished. The client streams response bodies,
reports redirects to the caller, and uses one connection per request. Its
default 30-second timeout covers the request and body. Set `Client.timeout`
to a negative duration to rely on the enclosing task's deadlines.

`net.dial_tls` uses system trust roots and verifies the server name by default.
Set `TLSConfig.ca_file` to use a specific PEM trust bundle and
`TLSConfig.server_name` to override the name for verification. DNS and TLS use
an embedded Go helper launched on demand. Deployments using those features need
Linux 5.4 or newer with executable memory file descriptors and pidfds available.

## HTTP server

`net/http` provides `Handler`, `ServerRequest`, `ResponseWriter`, and
`ServeMux`. Register handlers before serving. The mux accepts method-qualified
patterns, single-segment wildcards such as `/hello/{name}`, catch-all wildcards
such as `/files/{path...}`, and trailing-slash subtrees. Read a wildcard with
`r.path_value(name)`. A matching `GET` route also handles `HEAD`.

Request bodies with a content length or chunked framing stream through `r.body`.
The default body limit is 1 MiB. Increase it with `Server.max_request_body_bytes`.
The request line and headers have a combined 16 KiB limit. HTTP/1.1 connections
stay open by default, and HTTP/1.0 clients can opt into keep-alive. When a handler
leaves an upload unread, the server reuses the connection only if it can safely
discard the remaining fixed-length body from its read buffer.

Responses buffer by default. Call `r.flush()` in the handler to send the headers
and buffered bytes immediately. Further writes stream as chunks on HTTP/1.1.
HTTP/1.0 streaming closes the connection at the end of the response.

Use a `http.Server` instance for limits, timeouts, and shutdown. Set
`read_header_timeout`, `read_timeout` for the body, `write_timeout`, and
`idle_timeout` to positive durations to enable them. `Server.shutdown()` closes
the listener and idle connections, then waits for active responses to finish.
Call it from a separate task and use `task.with_timeout` to bound the wait.
The built-in server accepts plaintext HTTP/1.x.

## Structured Concurrency

`task` provides structured concurrency with implicit task-local cancellation
and scope-owned deadlines:

- `task.scope((s task.Scope) error => ...)` runs a fail-fast scope that waits for
  all child tasks spawned with `s.spawn(...)` to settle, cancelling siblings on
  the first error.
- `task.with_timeout(d, ...)` and `task.with_deadline(t, ...)` attach a tighter
  deadline to the scope and automatically cancel all child tasks and blocking
  `net` / `task.sleep` / `time.sleep` operations when it expires.
- `task.supervise((s task.Scope) error => ...)` isolates child errors while still
  propagating parent cancellation and waiting for all children to settle.
- `task.shield(d, ...)` runs cleanup in an uncancelled scope.
- `task.sleep(d)`, `task.canceled()`, `task.check_canceled()`, `task.err_canceled()`,
  and `task.err_deadline_exceeded()` support cooperative cancellation and error checks.

From the repository root, run the [example server](../example/main.baf) with
`baf run example/main.baf`, then call `curl http://localhost:8080/`,
`curl http://localhost:8080/hello/baf`, or `curl http://localhost:8080/health`.

## Planned Packages
- `fmt`: `format`.
- `io`: Core I/O interfaces (`Reader`, `Writer`, `Closer`, `ReadWriter`) and helpers.
- `os`: Files, environment variables, arguments, and process exit.
- `strings`: UTF-8 string utilities, builders, splitting, and searching.
- `sync`: Mutexes, wait groups, atomics, and channels helpers.
- `testing`: Test harness for `xxx.test.baf` files.
