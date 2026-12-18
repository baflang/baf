# Source locations

Status: implemented (December 2026).

Baf programs can find out where in the source a call was made. Panics name
the place that panicked, and helpers such as assertions and logging functions
can report the line of the code that called them. This serves three users:

- **The standard library.** Panics and assertion helpers point at user code.
- **User code.** Users can write their own tracked helpers.
- **`std/log`** (in design). A log record needs the caller's file and line,
  and getting them must cost nothing when the record is filtered out.

## API: `std/source`

```baf
pub type Location struct {
    pub file     str  // import path + file name: "net/http/server.baf"
    pub function str  // "name" or "Type.method"
    pub line     i32  // 1-based
    pub column   i32  // 1-based, in bytes
}

pub attr type TrackCaller struct {}

pub intrinsic fn here() Location    // this call's own location
pub intrinsic fn caller() Location  // the location of the call to this function
```

`source.caller()` is only valid directly inside a function annotated with
`@source.TrackCaller{}`. It is rejected in closures and in untracked
functions. These are compile errors, not runtime surprises.

### Why a new package

`std/runtime` is compiled into every program and cannot be imported, and
`std/hint` attributes promise not to change behavior. `TrackCaller` changes
both observable output and the calling convention. So it gets a small
user-facing package with no dependencies, which `std/runtime` imports for the
`Location` layout.

### Why two intrinsics

Rust's `Location::caller()` returns the caller's location in a tracked
function and its own location anywhere else. Baf splits this into two
intrinsics. `here()` is Zig's `@src()`. `caller()` is an error outside a
tracked function, so forgetting the attribute is a compile error, not a
silently wrong line.

## Semantics

| Situation | Location reported |
| :--- | :--- |
| Direct call `f()` or method call `x.f()` | that call |
| Tracked `f` calls tracked `g` | `f`'s caller, passed along the chain |
| `panic(...)` inside a tracked function | the tracked function's caller |
| A compiler-inserted check (bounds, nil, divide, shift) inside a tracked function | the check itself |
| `defer f()` | the `defer` statement; in a tracked function, its caller |
| Function value `v := f`, bound method value `v := x.f` | where the value was made |
| A call through an interface | the method's declaration |
| `main`, tests, benchmarks marked tracked | their declaration |
| A closure inside a tracked function | the closure's own call sites; closures are not tracked |

Inside a tracked function, compiler-inserted checks keep their own position,
as in Rust. A tracked helper that wants an out-of-range index blamed on its
caller checks the index itself and calls `panic`.

File paths are the package's import path plus the file name. Module packages
use `<module name>/<dir relative to baf.toml>/<file>`, and standard library
packages use their std path. So binaries don't depend on the checkout
directory and don't leak home directories, and builds stay reproducible.

## Implementation

- **Constants.** Each distinct (file, function, line, column) becomes one
  private constant `BafLocation` global (`{str, str, i32, i32}`, the
  `source.Location` layout), so equal positions share one global.
- **Hidden parameter.** A tracked function takes a trailing `ptr` parameter.
  A direct call passes a constant for its own position, or the caller's
  incoming pointer when the caller is tracked. `source.caller()` loads
  through that pointer, and `source.here()` loads a constant.
- **Function values and bound method values.** These get a wrapper or thunk
  for each (function, creation site) pair, with the location baked in.
  Untracked functions keep one shared wrapper.
- **Interface thunks** pass the method's declaration location, because the
  interface calling convention has no slot for it.
- **Deferred calls** that need a location keep it in the defer environment
  when it is only known at run time, which happens inside a tracked function.
  Locations are constants outside the heap, so the GC doesn't trace that
  field.
- **Checks.** Codegen tracks the innermost expression or statement span
  (`FuncCtx::cur_span`). Every check panic (`baf_rt_bounds_panic` and the
  others) and `baf_rt_panic_str` / `baf_rt_panic_arg` take a location as
  their last argument and print:

  ```
  panic: index out of range [5] with length 2
      at app/main.baf:4:9 in main
  ```

### Cost

- **Calls to tracked functions:** one pointer argument, a constant address in
  the common case.
- **Checks:** one extra constant argument on the cold path. Panic calls with
  identical arguments can no longer be merged, because each check now has its
  own location.
- **Binary size:** one 40-byte constant per distinct check or call site, plus
  shared file and function name strings.

Measured on the benchmarks at `--optimized`, against the compiler before this
change (December 2026):

| Benchmark | `.text` before | `.text` after | Change | Run time |
| :--- | ---: | ---: | ---: | :--- |
| sort (random 32K) | 66,888 | 69,576 | +4.0% | unchanged (noise) |
| json | 138,695 | 144,823 | +4.4% | unchanged |
| regexp (logs) | 158,295 | 166,231 | +5.0% | unchanged (noise) |
| hashmap_churn | 60,391 | 62,855 | +4.1% | unchanged (noise) |
| matmul | 48,169 | 50,169 | +4.2% | within noise |
| binary_trees | 47,817 | 49,609 | +3.7% | within noise |
| hashmap | 56,569 | 59,065 | +4.4% | unchanged |

In `json`, check panic call sites went from 164 (after LLVM merged identical
ones) to 388. The location constants added 9.2 KB of `.data.rel.ro`, and the
whole file grew from 188 KB to 205 KB (+8.8%). If the size matters, the
standard fix is Go's: no argument at all, with the runtime mapping the panic
call's return address to a location through a table. That needs per-call-site
labels in the emitted code.

## Guidance for `std/log`

- Make the user-facing entry points (`log.info`, `(l *Logger).info`, and so
  on) tracked functions or methods on a concrete type, and make internal
  helpers tracked too, so the location passes through them.
- Pass the `Location` to back ends (handlers, sinks) as a field of the
  record, never through tracking. Interface calls report the declaration.
- Building the record is cheap because a `Location` is copied from a
  constant. Keep formatting of the location lazy, so it happens only when a
  record is actually written.
- Variadic entry points work, including calls that spread a slice with
  `...args`.

## Not done yet

- Track interface method calls. This would need a location slot in the
  interface calling convention.
- Debug info (DWARF line tables). That would allow stack traces, which this
  design does not attempt.
- Recover the size cost (about 4% of `.text`, see Cost) with return-address
  tables, if it matters.
