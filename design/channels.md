# Channels and waiting on several

Status: implemented in [channel.baf](../std/task/channel.baf) and
[select.baf](../std/task/select.baf).

A channel passes values between tasks. `task.select` waits for the first of several channel
operations and timers. Both are library code in `std/task`, with no new syntax, and need one
addition to the runtime.

```baf
type Event enum { idle, line(str), resize(i64) }

try for ev := range task.select_each<Event>(
	lines.on_recv(s => Event.line(s)),
	sizes.on_recv(w => Event.resize(w)),
	task.after(time.seconds(30), Event.idle),
) {
	switch ev {
	case .line(s): show(s)
	case .resize(w): layout(w)
	case .idle: return nil
	}
}
```

The cases turn different channel types into one enum. The loop body is an ordinary `switch`, so it
must handle every variant, and `return`, `try` and `break` work as usual.

## Channels

```baf
pub fn channel<T>(capacity i64) *Channel<T>

pub fn (c *Channel<T>) send(v T) error
pub fn (c *Channel<T>) recv() (T, error)
pub fn (c *Channel<T>) items() iter.TrySeq<T>
pub fn (c *Channel<T>) close() void

pub fn (c *Channel<T>) try_send(v T) (bool, error)
pub fn (c *Channel<T>) try_recv() (T, bool, error)
pub fn (c *Channel<T>) send_timeout(v T, d time.Duration) error
pub fn (c *Channel<T>) recv_timeout(d time.Duration) (T, error)

pub fn (c *Channel<T>) sender() Sender<T>
pub fn (c *Channel<T>) receiver() Receiver<T>

pub fn err_closed() error
```

- **Capacity** is required. 0 hands each value directly to a receiver. There is no unbounded
  channel, since it hides a slow consumer until memory runs out.
- **Order:** values leave in the order they entered. Blocked senders and receivers are served first
  come, first served.
- **Closing** may be done from either side and more than once. Afterwards `send` returns
  `err_closed()`, also in tasks already blocked in it. `recv` returns the values left in the
  buffer, then `err_closed()`.
- **Cancellation** ends every blocking call with `err_canceled()` or `err_deadline_exceeded()`. A
  task that is already cancelled gets the error even if a value is ready, as with `task.sleep`.
- **No lost values:** an operation either happens and returns `nil`, or returns an error and has no
  effect.
- **`items()`** ends normally when the channel is closed and drained. `try for` passes on other errors.
- **`send_timeout` and `recv_timeout`** return `err_deadline_exceeded()` when `d` has passed,
  without losing or misreporting an operation that completed at the last moment.

Two directional handle types, `Sender<T>` (`send`, `try_send`, `send_timeout`, `on_send`, `close`)
and `Receiver<T>` (`recv`, `try_recv`, `recv_timeout`, `items`, `on_recv`, `close`), let a function
accept only one direction while still participating in `select` and closing the channel. They are
thin value wrappers around `*Channel<T>`, obtained with `c.sender()` and `c.receiver()`.

## Waiting on several

```baf
// One wait. Performs exactly one case, or returns an error and performs none.
pub fn select<R>(cases ...Case<R>) (R, error)
// Waits again and again, until every channel is closed and drained.
pub fn select_each<R>(sources ...Source<R>) iter.TrySeq<R>

pub fn (c *Channel<T>) on_recv<R>(f fn(T) R) Source<R>
pub fn (c *Channel<T>) on_send<R>(v T, result R) Case<R>
pub fn after<R>(d time.Duration, result R) Source<R>
```

- **Choice:** `select` checks ready cases in a uniform random order, so every ready channel has an
  equal chance and a busy channel cannot starve the others. For priority, call `try_recv` on the
  important channel first.
- **Timers** win only if no channel is ready. `after` with a duration of 0 is therefore the
  equivalent of Go's `default`. In `select_each` the time starts again at each wait, which makes it
  an idle timeout. For a limit on the whole loop, use `task.with_timeout`.
- **Closed receives** drop out once drained. When that leaves no channel case, `select` returns
  `err_closed()` and `select_each` ends, even if a timer is left. A remaining send keeps `select`
  waiting.
- **Closed sends** make `select` return `err_closed()` at once. Dropping such a case would lose its
  value silently.
- **`nil` cases** are ignored, so a case can be switched on and off. If all are `nil`, `select` panics.
- **A case** is immutable and may be reused freely, including in multiple `select` calls at once
  across tasks. Each blocking `select` (or `select_each` loop) binds its own per-wait state.
- **`on_send`** evaluates its value up front but sends it only if chosen. It returns a `Case`, not a
  `Source`, so `select_each` cannot send the same value repeatedly.
- **`R` is written out,** as in `select<Event>(...)`. The compiler cannot infer it from receives and
  timers alone.
- **`f` runs after the choice**, in the receiving task and outside any lock.

A relay that receives and sends at once, with bounded storage, uses all of this:

```baf
type Step enum { sent, got(Job) }

for {
	var recv task.Case<Step>
	var send task.Case<Step>
	if len(held) < limit {
		recv = in.on_recv(job => Step.got(job))
	}
	if len(held) > 0 {
		send = out.on_send(held[0], Step.sent)
	}
	step := task.select<Step>(recv, send) catch err {
		if errors.is(err, task.err_closed()) {
			return nil
		}
		return err
	}
	switch step {
	case .got(job): held = append(held, job)
	case .sent: held = held[1:]
	}
}
```

When `in` closes, its case drops out and the send case empties `held`. Then no channel case is left,
and the relay ends.

### What it does not cover

- **Sockets, processes and other I/O.** A task that reads and sends to a channel covers these.
  The runtime could offer them as cases later.
- **Being told which channel closed.** Use one `items()` loop per channel, or send a final variant
  such as `.done` before closing.

## Why not a `select` statement

The alternative is syntax:

```baf
select {
case s := try lines.recv(): show(s)
case w := try sizes.recv(): layout(w)
case try out.send(job): sent++
case after time.seconds(30): return nil
}
```

| | `task.select` | `select` statement |
|---|---|---|
| New syntax | None | A keyword, plus parser, formatter, sema, codegen and editor support |
| Different value types | Mapped into an enum | Each case has its own variable |
| Missing case | Compile error, from `switch` | Not detected |
| Set of cases | Can be built at run time | Fixed in the source |
| Reuse in a loop | `select_each` sets up its cases once | Set up at each pass |
| Cost of each wait | Heap-allocated case objects | None beyond the wait |
| Reading | An extra enum for small cases | Shorter for small cases |

The library form was chosen, since it needs no language change and gains the exhaustive `switch`. A
statement could use the same runtime support, so it can be added later without changing channels.

Other options considered:

- **A task per channel that sends into one queue**, as Zig's `Io.Select` does. A task may already
  hold a value when another one wins, and the caller has to collect it.
- **Go's `<-` operators.** They cannot return an error, which is how cancellation arrives in Baf.
- **`send, recv := make(chan, T)`.** Rust splits the handles so that dropping the last one closes the
  channel. Baf has no destructors, so `channel<T>(cap)` returns one `*Channel<T>`, and
  `c.sender()` / `c.receiver()` hand out directional `Sender<T>` / `Receiver<T>` value wrappers when
  a signature wants to restrict direction (unlike interfaces, concrete wrappers can also carry the
  generic `on_send<R>` / `on_recv<R>` methods).

## Implementation

`baf_task_futex_wait` cannot be cancelled, so channels could not be built on it. The runtime gained
`baf_task_signal_wait` in [cancel.baf](../std/runtime/cancel.baf): it waits for a change of one word, a
deadline or a cancellation. Everything else is ordinary code in `std/task`.

- **`Waiter`** is one wait of a task. Its state word starts at 0, and whoever changes it decides how the
  wait ends: the task at the other end of a channel, or the waiting task itself after a deadline or a
  cancellation. This is what makes `select` perform exactly one case and lose no value.
- **`Entry`** is one operation of a waiter, in its channel's queue of senders or receivers. A plain
  `send` or `recv` has one and `select` has one per case. The value moves before the claim, since the
  waiting task can go on right after it.
- **`select`** first looks for a ready case, one channel at a time. If there is none, it locks its
  channels in address order, so that two tasks cannot wait for each other's
  locks. It performs a ready case or adds all entries, and then unlocks and waits. Afterwards it takes
  the other entries off their queues, under the same locks.
- **`baf_task_signal_wake`** claims the task while it holds the lock of the wait queue. The task needs
  that lock to end its wait, so a late wake cannot hit its next one. Each word supports one waiting
  task at a time; waking a single partner passes `handoff = true` to run it next on the current
  worker, while `close()` collects waiters, unlocks `c.mu`, and wakes them with `handoff = false`.

In a program that starts no tasks, a wait without a deadline panics, since nothing could end it. In
other programs, tasks that all wait for each other hang, as with locks.

Channels replaced the 1 ms sleep loops in `lock_for_io` in [conn.baf](../std/net/tls/conn.baf) and
`Server.shutdown` in [http.baf](../std/net/http/http.baf), as well as the uncancellable
`sync.WaitGroup` wait in `issue_call` in [manager.baf](../std/net/acme/autocert/manager.baf).

## Pitfalls for users

- **A consumer that stops early** must close the channel or cancel the scope. Otherwise its
  producers stay blocked and the scope never ends.
- **A bare `ch.send(v)`** compiles and ignores the error. A warning for ignored errors would help
  here, and is a separate decision.
- **`task.with_timeout` around a single `recv` or `send`** returns the deadline error only if the
  operation did not happen: a scope reports a cancellation only if a task in it was told. But
  `recv_timeout`, `send_timeout` and `after` cost less.

## Tests

[channels.test.baf](../std/task/internal/channels/channels.test.baf) has most of them. In its main race
test, senders and receivers meet timeouts, cancellations and close, and the values that were sent and
received must add up. The tests were checked by breaking the code in six ways, each of which made them fail.

They are a package of their own because the 1280 stack traces in the test of `task.contain` take time
in proportion to the package's debug info.

## Waking the other task

A worker that wakes a single partner task through a channel places it in `Worker.next_task` in
[task.baf](../std/runtime/task.baf), so it runs next as soon as the running task parks, moving any
previous `next_task` onto the worker's queue. Tasks that pass on values are often about to park, so
staying on one worker keeps their caches warm and avoids unnecessary cross-worker handoffs.

Three rules keep such a task from waiting too long:

- **Stealing:** idle workers steal from other workers' regular queues first, and then from their
  `next_task` slot if no regular queue has work. This avoids delaying stealing of unrelated tasks or
  burning CPU spinning on a handoff timer, while still letting a worker run its own handed-off task
  when other work is available elsewhere.
- **Turns:** after 32 tasks in a row from `next_task`, the queue gets its turn. Two tasks that keep
  waking each other would otherwise hold up all others on one CPU.
- **Blocking:** a system call that can block gives `next_task` to other workers, like the rest of
  the queue.

[task_fairness.baf](../tests/e2e/task_fairness.baf) verifies these rules on one CPU and on multiple
CPUs (with and without active network/timer pollers). `Channel.close()` wakes its waiters through
the regular queue (`handoff = false`) outside the channel mutex. Mutexes and `WaitGroup` also use
the regular queue.

## Measurements

Nanoseconds per value on 2026-12-23, x86-64 (Ryzen 7 7840HS) with 16 CPUs, optimized, against Go 1.27.5.
Medians of three runs.

| | Baf | Go |
|---|---:|---:|
| Send and receive in one task, capacity 1 | 19 | 17 |
| Ping-pong between two tasks, capacity 0 | 178 | 180 |
| 1 sender, capacity 0 | 88 | 97 |
| 1 sender, capacity 128 | 21 | 24 |
| 8 senders, capacity 0 | 99 | 122 |
| 8 senders, capacity 128 | 43 | 31 |
| 8 senders, capacity 128, about 100 ns of work per value | 155 | 138 |
| 8 senders, capacity 128, about 1 us of work per value | 199 | 413 |
| 32 senders, capacity 128, about 1 us of work per value | 288 | 394 |
| `select` over 2 channels, one ready | 69 | 47 |
| `select_each` over 2 channels, capacity 128 | 42 | 57 |
| `select_each` over 8 channels, capacity 128 | 49 | 218 |

- **`select`** first tries the cases one at a time in a uniform random permutation (stack-allocated
  for up to 16 cases), locking one channel at a time. Only a wait needs all of them. `select_each`
  binds its per-wait case slots once before the loop.
- **Other work** against the runtime before `next_task`: starting tasks takes about 20% less time.
  Mutexes, allocation, 131,072 idle tasks, and HTTP with 16 and 2,048 connections did not change
  measurably.

## Later

- A `select` statement, if the allocations of `select` or its enum get in the way.
- A warning for ignored errors, which would find a bare `ch.send(v)`.
