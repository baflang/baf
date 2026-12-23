# Panics

A panic reports a bug: an index out of range, a nil pointer, or a call of
`panic`. It prints its message and a stack trace and ends the process with
status 1. Deferred calls do not run. Expected failures are `error` values
([errors.md](errors.md)).

A server should not lose every connection to a bug in one handler. For that,
`task.contain` runs a function and returns its panic as an error:

```baf
err := task.contain(() error => run_job(job))
if p, ok := unbox<*task.PanicError>(err); ok {
	logger.error("job panicked", log.string("panic", p.message), log.string("trace", p.trace))
}
```

## Why not `recover`

Go's `recover` lets any function with a deferred call swallow a panic and
return normally, so it also gets used for ordinary control flow. `contain` marks one
boundary, in the caller, around work that can be thrown away as a whole. The
result is an `error` that callers cannot miss, and the code that panicked
never goes on.

## Semantics

- A contained panic prints nothing. `PanicError` has the message (cut at 64 KiB,
  together with the trace) and the trace.
- The deferred calls between the panic and the boundary run, newest first, each
  once. One that panics replaces the panic, and the rest still run.
- Boundaries nest. The innermost one gets the panic.
- Cancel scopes, deadlines and `task.Local` values inside the boundary are left.
- A boundary belongs to its task. A child task's panic cancels the child's scope,
  waits for the other children, and then goes on in the task that made the
  scope, with the child's message and trace. This also holds for `supervise`.
  If no boundary is around the scope, a child's panic ends the process at once.
- `baf test` runs each test in a boundary of its own kind: the panic prints at
  once, the test fails, and the next one runs. If the test still has other tasks, the
  process ends as it did before, because they might wait for the test forever.

## Errors that always end the process

`contain` cannot help when shared state is already wrong or the runtime cannot go on:

| Error | Why |
| --- | --- |
| Out of memory, heap corruption, invalid sizes in the allocator | The runtime cannot allocate, or its data is wrong |
| Stack overflow | It is found by a fault in any instruction, where no state is known |
| A failed check inside a `runtime fn` | The runtime may hold its own locks |
| A task that cannot be started | The scope would wait for it forever |
| Misuse of `sync.Mutex`, `RWMutex` or `WaitGroup` | Other tasks rely on the lock |
| `crypto/rand` cannot get bytes from the kernel | A caller that went on might use a key that is not random |

In the compiler, `mark_fatal` adds a call to `baf_rt_panic_is_fatal` before the
panics of a `runtime fn`. Code in std that needs a fatal panic calls it too. Use it only when
going on could harm code outside the boundary. Wrong arguments, such as an invalid
range for `crypto/rand`, are ordinary panics.

## Implementation

[contain.baf](../std/runtime/contain.baf),
[panic.baf](../std/runtime/panic.baf),
[defers.baf](../compiler/codegen/defers.baf)

There are no unwind tables. A function with deferred calls keeps the head of
their list in a slot of its GC root frame, and the slot's number plus one is in the
upper half of the frame's `count`. The collector uses the lower half.

1. `baf_task_contain` saves the stack pointer, the newest root frame, the stack
   segment and its limit, and the cancel scope in a `Boundary` on the stack.
   `call_in_boundary` saves the callee-saved registers and calls the function.
2. A panic writes its report to a static buffer. If the task has a
   boundary and the panic is not fatal, the report is copied out of the buffer, which
   other tasks can then use.
3. `unwind` walks the root frames down to the boundary's. It takes each deferred
   call off its list and runs it, on top of the stack that panicked. Such a
   call can block, allocate, contain panics of its own, or panic.
4. `resume_boundary` restores the registers, and the call returns 1.

Stack segments that the panic left stay in the task's chain and are used again.

## Locks in std

A panic that skips an unlock used to be harmless. Now the next user would wait
forever, so a lock in std that is held while code of the caller runs is
released by a deferred call:

- `net/tls`: the handshake (`get_certificate` and other callbacks). A handshake that
  panicked fails when it is tried again. A write that panicked fails all later
  ones, because the peer may have part of a record.
- `net/http`: closing listeners and connections in `shutdown`.
- `net/websocket`: Close frames.
- `net/acme/autocert`: account calls, and the entry that other callers of
  `get_certificate` wait for.
- `os/exec`: the wait group of the tasks that copy input and output.

Locks around plain field accesses need no `defer`. The locks inside sockets and files
are held only in `runtime fn` code, whose panics are fatal.

## Cost

Measured on x86-64 on 2026-12-23, against the commit before:

- A call with one `defer`: 39 ns to 40 ns, within noise. An empty `task.scope`: 49 ns, unchanged.
- The HTTP benchmark: 1–2% fewer requests per second on kept connections, and
  0.5–2% fewer with a connection for each request.
- Size of `.text` and read-only data: 19 KB more for the HTTP benchmark (7%) and 8 KB
  for the JSON one (4%). 64 KiB more `.bss`, for the report.
- A contained panic takes about 0.65 ms, nearly all of it for the trace (0.02 ms
  in a program built with `--strip`), and traces are made one at a time. Panics must stay rare: a client that can cause them
  at will can keep a server busy.
