# Error wrapping and inspection

Errors stay the built-in `error` interface. This design adds one convention for an error that
carries another error, and three functions in `std/errors` that look through such chains:
`errors.is`, `errors.as` and `errors.wrap`. It needs no compiler or runtime changes: everything
here is ordinary Baf over `unbox<I>`, generics and interface `==`, all of which a prototype has
exercised.

## Why now

Error inspection is part of every package's public API, and each package currently does it its
own way:

- Sentinel getters plus `is_*` helpers that compare with `==`: `io.is_eof`, `task.is_canceled`,
  `task.is_deadline_exceeded`, `net.is_closed`, `cipher.is_authentication_failed`. There are 111
  call sites across std, tests and tools.
- `os.is_not_exist`, `os.is_exist` and `os.is_permission` search the message for `"(errno 2)"`
  and similar strings. Any error whose text happens to contain that matches, and an `os` error
  that a caller has wrapped with more context still matches only by luck.
- Adding context flattens the error into a string: `errors.new("pem: " + err.error())` in
  `encoding/pem`, `os/env` and `encoding/toml`. After that, no caller can tell what went wrong
  underneath.
- `net` reports socket failures as `errors.new("net: connect failed (Linux errno 111)")`, so a
  caller cannot test for a refused connection without parsing text.

`net/tls` and X.509 verification are next on the roadmap, and they will add alerts, verification
failures and policy rejections, which callers need to tell apart even after an HTTP client has
added context to them. That error surface should be built on this design from the start rather
than migrated later.

## The convention

An error that carries another error has a public method:

```baf
pub fn (e *PathError) unwrap() error
```

An error that should match a target other than itself has a public method:

```baf
pub fn (e Errno) is(target error) bool
```

`std/errors` names both shapes:

```baf
pub type Wrapper interface {
	unwrap() error
}

pub type Matcher interface {
	is(target error) bool
}
```

Both methods must be `pub`. `errors.is` and `errors.as` find them with `unbox<Wrapper>` and
`unbox<Matcher>` inside the `errors` package, and a private method only counts in the package that
declares it (SPEC §6.2).

An error's chain is the error itself, then whatever its `unwrap()` returns, and so on until an
error without `unwrap`, or `unwrap()` returns `nil`. One error wraps at most one other. Errors that
combine several (`errors.join`) are left for later; see below.

## Functions

```baf
// Reports whether any error in err's chain equals target, or matches it
// through an `is` method.
pub fn is(err error, target error) bool

// Returns the first error in err's chain whose dynamic type is T, or that
// implements T when T is an interface.
pub fn as<T>(err error) (T, bool)

// Returns the error that err wraps, or nil.
pub fn unwrap(err error) error

// Returns an error whose message is msg + ": " + err.error(), and which
// unwraps to err. Returns nil when err is nil.
pub fn wrap(err error, msg str) error

// Unchanged.
pub fn new(msg str) error
```

### `is`

At each error `e` in the chain, `is` returns `true` when `e == target` or when `e` is a `Matcher`
whose `is(target)` returns `true`. `is(nil, nil)` is `true`, and `is(err, nil)` is `false` for a
non-`nil` `err`, as with `==`.

Interface `==` compares dynamic types and then values, so a sentinel matches only itself. When the
two dynamic types are the same and uncomparable (a struct error value holding a slice, say), `==`
panics. Errors of different types never reach that comparison, so the rule is narrow: **a target
passed to `is` must be comparable.** In practice targets are sentinels, and every sentinel in std
is a pointer to a package-level value. The documentation for `is` states this rule.

### `as`

```baf
pe := errors.as<*os.PathError>(err) or { return err }
fmt.println(pe.path)

errno, ok := errors.as<os.Errno>(err)
```

`as` returns the value instead of storing it through a pointer argument, so it composes with `or`
and `catch` like other comma-ok results. `T` is written explicitly because nothing in the arguments
determines it. Each step is `unbox<T>(e)`, which handles both concrete types and interfaces. `T`
has no constraint. `as<i64>` compiles and simply never matches, the same as `unbox<i64>` in
generic code.

### `wrap`

```baf
cfg := os.read_file(path) catch err {
	return nil, errors.wrap(err, "load config")
}
// "load config: open /etc/app.toml: no such file or directory (errno 2)"
```

The argument order follows the error flow: the error first, then what was being done. Returning
`nil` for `nil` lets `return errors.wrap(f(), "step")` work without a check. The concrete type,
which holds `msg` and `err`, is private: callers inspect what it wraps, not the wrapper. A package
that wants a different message shape, such as TOML's `"... at key x"` suffix, defines its own error
type with `unwrap()`.

### What stays as it is

- `try` propagates errors unchanged, and `catch` binds the outer error. Both are unaffected.
- `switch type err` sees only the outermost type. Once errors can be wrapped, code that needs an
  inner type uses `errors.as`. The SPEC's error section gets a sentence saying so.
- `err == io.eof()` remains correct and cheap. The `io.Reader` contract says end of input is
  returned as `io.eof()` itself, never wrapped, so read loops keep comparing directly.

## Standard library changes

### Remove the `is_*` helpers

Remove `io.is_eof`, `task.is_canceled`, `task.is_deadline_exceeded`, `net.is_closed`,
`cipher.is_authentication_failed`, `os.is_not_exist`, `os.is_exist` and `os.is_permission`.
Callers write `errors.is(err, task.err_canceled())`, or `err == io.eof()` in read loops. Baf has
no compatibility promise yet, and keeping one way to ask the question is worth the 123 mechanical
edits.

`net.is_closed` hides its sentinel, so `net` gains `pub fn err_closed() error`.

Sentinel getter names stay as they are (`io.eof()`, `task.err_canceled()`,
`cipher.authentication_failed()`). New sentinels use the `err_` prefix. Getters exist because a
package-level interface value is not a compile-time initializer. Allowing `&global` in an
interface-typed package variable would let sentinels become variables, but that is a separate
change and not needed here.

### `os`: errno as a value

```baf
// A Linux error number from a failed system call.
pub type Errno struct {
	pub code i64
}

// "no such file or directory (errno 2)"
pub fn (e Errno) error() str

// Matches err_not_exist() for ENOENT, err_exist() for EEXIST and
// err_permission() for EPERM and EACCES.
pub fn (e Errno) is(target error) bool

pub fn err_not_exist() error
pub fn err_exist() error
pub fn err_permission() error
```

Baf has no named integer types, so `Errno` is a one-field struct. It is a value type with a
comparable field, so `errors.is(err, os.Errno{code: 111})` works too.

`PathError` keeps `op`, `path` and `code` and gains `unwrap()`, which returns `Errno{code: code}`.
Its message does not change. `os.is_not_exist(err)` becomes
`errors.is(err, os.err_not_exist())`, and that still works after any number of `wrap` calls.

### `net`

`socket_error` returns `errors.wrap(os.Errno{code: -result}, "net: " + op)` for errors it does not
already map to a sentinel. `"net: connect failed (Linux errno 111)"` becomes
`"net: connect: connection refused (errno 111)"`, and callers can test for it with
`errors.is(err, os.Errno{code: 111})`. Named sentinels such as `net.err_connection_refused()` can
follow when a caller needs one. Cancellation and deadline errors stay the `task` sentinels, which
callers already compare against.

### `task`

`Scope` keeps the first error that is not a cancellation (`task.baf:92`), and it decides this with
`is_canceled`. Use `errors.is(err, err_canceled())` instead, so that a child that wraps the
cancellation it received still counts as canceled.

### Flattened context

Change `errors.new(prefix + err.error())` to `errors.wrap(err, prefix)` in `encoding/pem` and
`os/env`. `encoding/toml`'s convert errors put the context after the message, so they get a small
private error type with `unwrap()`. Then sweep the rest of std for the same pattern.

## Costs

- `is` and `as` do one `unbox<Matcher>` or `unbox<T>`, and one `unbox<Wrapper>`, per chain link.
  Each is an itab lookup. Chains are short and these calls happen only on error paths.
- `wrap` allocates one small object. `PathError.unwrap` boxes an `Errno` value, which can allocate,
  but only when someone inspects the chain.
- No compiler, runtime or collector changes. The `errors` package stays free of imports.

## Tests

- `std/errors`: `is` and `as` at depths 0 to 3; through a `Matcher`; a `nil` error and a `nil`
  target; `as` with concrete, pointer and interface `T`; `wrap(nil, ...)`; and `unwrap` on an error
  that does not wrap anything.
- `os`: a missing file, an existing file and a permission failure match their sentinels, both
  directly and after two `wrap`s; the message is unchanged.
- `net`: a refused connect matches `os.Errno{code: 111}`. Cancellation during a wrapped dial still
  matches `task.err_canceled()`, and `Scope` still prefers the real error to a wrapped
  cancellation.
- Existing e2e tests and the HTTP benchmarks pass unchanged after the helpers are removed.

## Order of work

1. `std/errors`: the interfaces, `is`, `as`, `unwrap`, `wrap`, with tests and a SPEC note.
2. `os.Errno`, the sentinels, and `PathError.unwrap`. Remove the string-matching helpers.
3. `net` errno errors, `net.err_closed()`, and `task.Scope`.
4. Remove the other `is_*` helpers and update their 111 call sites.
5. Change flattened context to `wrap` across std.

Steps 1 and 2 already improve things on their own, and each step leaves the tree passing.

All five steps are done. Step 5 also gave `os/exec.Error` and `flag.ParseError` an `unwrap`
method, made `exec` report `os.Errno` values instead of "errno N" text, and replaced `bufio`'s
string comparison with an `err_buffer_full()` sentinel. `net` dial errors now name the port as
well as the host.

## Later

- **`task.Scope` reporting every error.** `errors.join` exists: it drops nil errors, joins
  messages with newlines, copies its arguments, and carries them through a public
  `unwrap_all() []error` (`errors.MultiWrapper`) that `is` and `as` walk in order, depth first.
  `errors.unwrap` returns nil for a joined error. `Scope` still keeps only the first real error;
  joining the rest waits for a caller that needs them.
- **Context in `try`.** If `catch err { return ..., errors.wrap(err, "...") }` becomes common
  after the migration, measure how often and consider a short form for it. The current syntax
  handles it, so wait for data.
- **Error locations.** `wrap` could be `@source.track_caller()` and record where it was called, so
  tools could print a trace of error locations. Tracking passes a hidden argument to every call,
  and the measured cost was about 4% of `.text` for panics. Decide once `wrap` is used widely
  enough to measure.
- **Sentinel variables**, as described under Standard library changes.
