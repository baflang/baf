# Fallible push iterators

Status: implemented, including `csv.Reader.records()`.

A push iterator may return `error`, and `try for` ranges over it, propagating that error to the
enclosing function. `std/iter` names the new shapes `TrySeq` and `TrySeq2`. Infallible iterators
and plain `for` do not change.

```baf
try for user := range pool.query<User>(sql) {
	fmt.println(user.name)
}
```

`pool.query` stands for a future `database/sql` API. The first real user is `encoding/csv`, below.

## Why

Streams of rows, records and file entries can fail between any two items, and again when they are
closed. Today an iterator can only report that by yielding the error as a second value:

```baf
for record, err := range records {
	try err
	...
}
```

This has two problems:

- **Errors are easy to lose.** Nothing makes the body check `err`.
- **Cleanup errors after an early exit cannot be reported.** Once the body has stopped the loop,
  calling `yield` again panics, so an iterator whose `close` fails has no way to say so.

A returned error solves both. The iterator can report it after `yield` has returned `false`, and
the compiler can require the loop to handle it.

## Types

```baf
// TrySeq is a push iterator over single values that can fail.
pub type TrySeq<V> = fn(fn(V) bool) error

// TrySeq2 is a push iterator over pairs of values that can fail.
pub type TrySeq2<K, V> = fn(fn(K, V) bool) error
```

`Seq` and `Seq2` keep returning `void`, so a signature shows whether iteration can fail. As with
`Seq`, these are aliases: any function of the right shape works, including `fn(fn() bool) error`.

## Syntax

```baf
try for v := range seq { ... }
try for k, v := range seq { ... }
try for range seq { ... }
```

`try for` is a statement. `try` followed by `for` is a syntax error today, so no existing program
changes meaning.

- The iterable must be a push iterator that returns `error`. `try for` over anything else is a
  compile error, as is `try` on a `for` loop without `range`.
- Plain `for` over an iterator that returns `error` is a compile error. A call statement may
  silently drop an `error`, so without this rule nothing would catch the mistake. The message
  suggests `try for`.
- As with `try expr`, the enclosing function's return type must end in `error`, and a closure needs
  an explicit return type wherever `try expr` would.
- As with other push iterators, it is not allowed in `runtime fn`.

`try for` covers only the iterator's own error. A call in the body still needs its own `try`, and
one without it behaves as it would in any other loop.

### Why not `for v := try range seq`

The error arrives when the iterator returns, after any number of iterations, so it belongs to the
loop and not to one step of it. `try range seq` is also one swap away from `range try seq`, which
is already valid and means something else: unwrap a `(Seq<V>, error)` once, before the loop. With
`try for`, the two combine clearly:

```baf
try for user := range try open_users(path) {
	fmt.println(user.name)
}
```

The inner `try` covers opening. The outer one covers iteration and cleanup.

## Semantics

The loop runs as it does for an infallible push iterator. When the iterator returns, its error and
the way the body exited decide what happens:

| Body exit | Iterator returns `nil` | Iterator returns `err` |
| --- | --- | --- |
| Ran to completion, or `break` | continue after the loop | return `err` |
| `return` with a `nil` error | return the body's values | return `err` |
| `return` or `try` with a non-`nil` error | return the body's error | return the body's error |

"Return `err`" means what it means for `try expr`: the enclosing function returns zero values for
any leading results, then `err`.

**A cleanup error replaces a successful return.** In this function, a failed close returns
`(User{}, err)` and not the user:

```baf
fn first_user(pool *Pool) (User, error) {
	try for user := range pool.query<User>(sql) {
		return user, nil
	}
	return User{}, err_no_users()
}
```

It has to. Saving the user, using `break` and returning it after the loop would propagate the
error, and the two spellings should not differ in whether a failure is seen.

**The body's own error always wins**, because it is why the loop stopped. The iterator's error is
dropped, not joined, so callers that compare errors with `==` still work.

The rest follows from the existing rules:

- `continue` makes `yield` return `true`.
- `defer` in the body runs when the enclosing function returns, after the iterator has finished and
  the result has been decided.
- Nested loops apply the table from the inside out. An error from an inner `try for` is, to the
  outer loop, a body exit with a non-`nil` error.
- Panics are unchanged, including those for ranging over a `nil` iterator, or for calling `yield`
  after it returned `false`, after the loop exited, or re-entrantly.

## Writing an iterator

When `yield` returns `false`, clean up and return `nil`, or the error from cleaning up. Do not
return an error meaning "stopped": stopping early is not a failure, and `try for` would propagate
it.

```baf
pub fn (r *Rows) all() iter.TrySeq<Row> {
	return yield => {
		for {
			row, ok, err := r.next()
			if err != nil {
				_ = r.close()
				return err
			}
			if !ok || !yield(row) {
				return r.close()
			}
		}
		return nil
	}
}
```

The iterator decides which of its own errors to report. Here a read error matters more than the
close error that may follow it.

Failing to start (a rejected query, a missing file) can be reported from inside the iterator, so
that one `try for` covers everything. Return `(iter.TrySeq<V>, error)` only when callers need to
know that opening succeeded before they start the loop.

## Handling the error locally

`try for` only propagates. To recover in place, move the loop into a function that returns `error`
and use `catch` on the call:

```baf
print_users(pool) catch err {
	fmt.println(err.error())
}
```

A `catch` form of the loop is left for later; see below.

## Compiler changes

- **Parser and AST.** The statement parser accepts `try` before `for`, and `ForRangeStmt` gains an
  `is_try` flag, which `ast_clone.hpp` copies.
- **Sema** (`typechecker_statements.cpp`). Accept `error` as an iterator's return type, enforce the
  rules under Syntax, and share the enclosing-return-type check with `TryExpr`. Like `TryExpr`, a
  `try for` sets `may_return` on every push-iterator loop *around* it, since its error returns
  through them. Its own `may_return` still depends only on its body.
- **Codegen** (`emit_push_iter_for_range`). The call returns an `error`, which is tested before the
  existing `did_return` branch:
  - If it is `nil`, continue as today.
  - If it is not, and the body returned a non-`nil` error, continue as today.
  - Otherwise return zero values and the iterator's error through the path `TryExpr` uses. That
    path (`emit_error_return`) already covers functions with `defer` and loops nested in another
    iterator's `yield`.
- **Collector.** Nothing allocates between the iterator's return and storing its error in the return
  slot, so the error needs no root of its own.
- **Other passes.** The reachability, runtime-mode and GC-analysis passes, the formatter and the
  VS Code grammar need no change.

There are no runtime changes. The cost is one `nil` test per loop, not per item, and plain `for`
loops generate the same code as before.

## First user: `encoding/csv`

```baf
// Iterates over the remaining records. Ends without error at EOF.
pub fn (r *Reader) records() iter.TrySeq<[]str>
```

It turns `io.eof()` into a normal end and returns any other error, so the read loop and its EOF
check become:

```baf
try for record := range reader.records() {
	...
}
```

A wrong field count ends the iteration with an error. Callers that want to continue past one keep
using `read()`, which returns the record along with the error.

This ships with the language change, so the design is tested on a real API before `database/sql`
depends on it.

## What this does not replace

- **Pull APIs.** Merging two result sets, or handing a half-read cursor to another function, needs
  a `next()` method. Types such as `csv.Reader` keep theirs, and the iterator is built on it.
- **`walk_dir`.** `break` could replace `fs.skip_all()`, but a `bool` from `yield` cannot express
  `fs.skip_dir()`. It stays as it is.

## Tests

- **Every cell of the table**, for functions returning `error` and `(T, error)`, with and without
  `defer`.
- **Failure points:** before the first item, between items, and in cleanup after `break`, after
  `return` and after a `try` in the body.
- **Nesting:** `try for` inside `for`, `for` inside `try for`, and `try for` inside `try for`, with
  the error coming from each level.
- **Forms:** zero, one and two variables; `range try open()`; closures; a `TrackCaller` function.
- **Collector:** a heap-allocated iterator error survives a collection forced in a deferred call.
- **Compile errors:** plain `for` over a fallible iterator; `try for` over an infallible iterator, a
  slice and an integer; `try for` without `range`; and an enclosing function that does not return
  `error`.
- **`csv.records()`:** normal end, a syntax error midway, a reader that fails, and `break` followed
  by more reads.

## Order of work

1. Parser, sema and codegen, with the tests above and the SPEC changes (§5 range loops, §7 `try`).
2. `iter.TrySeq` and `iter.TrySeq2`, `csv.Reader.records()`, and a section in the guide.

## Later

- **A `catch` form of the loop.** Wait to see how often callers need the wrapper function.
- **More iterators in std**, such as buffered lines and a stream of JSON values, once `records()`
  has been used for a while.
- **Adapters** such as `map` and `filter`. `std/iter` has none for `Seq` either, so decide both
  together.
