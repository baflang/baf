# The Baf Programming Language — Specification (v0.1 Draft)

**Baf** ([baflang.dev](https://baflang.dev)) is a statically typed, compiled, garbage-collected programming language with `PascalCase` types and `snake_case` values/functions, explicit `pub` visibility, explicit return types (including `void`), `<>` generics, and an LLVM backend. Baf prioritizes execution speed, memory efficiency, and fast debug builds.

---

## 1. Design Principles

| Aspect | Baf |
| :--- | :--- |
| **Visibility** | `pub` keyword (package-private by default) |
| **Naming convention** | `PascalCase` for types, `snake_case` for functions, variables, fields, packages |
| **Build profiles** | `debug` (`baf run` and `baf test`) and `optimized` (`baf build` and `baf bench`) |
| **Builtins** | `len`, `cap`, `new`, `make`, `append`, `delete`, `copy`, `panic` (no `print`/`println`; use `fmt` or `extern fn`) |
| **Generics** | `<T>` including method generics via monomorphization |
| **Interfaces** | Implicit (non-generic methods only satisfy interfaces; generic interfaces supported) |
| **Concurrency** | `task` structured scopes (`task.scope`, `task.with_timeout`, `s.spawn`) |
| **Testing** | `xxx.test.baf` |

### 1.1 Visibility (`pub`)
- Every top-level declaration (`func`, `type`, `var`, `const`) and struct field is **package-private** by default.
- Prefixing with `pub` exports the symbol or field to other packages:
  ```baf
  pub type User struct {
      pub id i64
      secret str
  }

  pub fn greet(u *User) void { ... }
  ```

### 1.2 Generics & Implicit Interfaces
- Type parameters use angle brackets: `fn map_slice<T, U>(items []T, f fn(T) U) []U`, `type Box<T> struct { value T }`, and generic methods `fn (b *Box<T>) transform<U>(...) U`.
- Generic functions, types, and methods are **monomorphized** at compile time for maximum runtime speed.
- **Method generics + implicit interfaces rule:** Generic methods use static dispatch only and do **not** participate in implicit interface satisfaction. Non-generic methods (including non-generic methods on a generic type like `Box<i64>`) participate in implicit interface satisfaction. Generic interfaces (`type Mapper<T> interface { ... }`) are allowed.

`map` can name a function, as in `slices.map(...)`. The `map[K]V` syntax still introduces a map type or literal.

#### Dynamic values

`any` can hold a value of any storable Baf type. Assignment to `any` and an explicit conversion such as `any(4)` preserve the source type.

```baf
payload := map[str]any{"msg": "foo", "code": 4}
code, ok := unbox<i64>(payload["code"])
```

`unbox<T>(v)` returns `(T, bool)`. It succeeds when the stored type is exactly `T`. On failure it returns the zero value of `T` and `false`. The zero value of `any` is `nil`. A typed `nil` keeps its type and can be unboxed to that type. An `any` can be compared with `nil`. Map keys require a comparable type.

Package-level `any` initializers accept compile-time values and `nil`. Boxing a non-pointer value at runtime can allocate.

The JSON encoder accepts boxed `nil`, strings, booleans, numbers, `[]any`, `map[str]any`, `json.Value`, `*json.Value`, and values boxed as `json.Marshaler`.

### 1.3 Build Profiles
- **`debug`** (`--debug`) targets a generic CPU and compiles with `-O0` (`CodeGenOptLevel::None`). It is the default for `baf run` and `baf test`.
- **`optimized`** (`--optimized` or `-O`) targets the build machine's CPU and compiles with LLVM `-O3` (`OptimizationLevel::O3`, `CodeGenOptLevel::Aggressive`). It is the default for `baf build` and `baf bench`.

### 1.4 Garbage Collection
- Baf uses a **precise shadow-stack mark-and-sweep garbage collector**.
- Heap allocations (`new(T)`, slices, maps, and escaped locals) carry exact `BafTypeDesc` pointer-offset or trace-hook metadata computed from LLVM's target `DataLayout`, with interior-pointer range tracking for sub-slices and field pointers.
- Functions that hold heap pointers maintain a stack-allocated `BafGcFrame` linked into a thread-local root stack so collection is 100% precise without conservative stack scanning.

### 1.5 Structured tasks (`task`)

Structured concurrency in `task` runs child tasks inside lexical scopes (`task.scope`, `task.with_timeout`, `task.with_deadline`, `task.supervise`, `task.shield`) on Baf's M:N task scheduler. `s.spawn(() error => ...)` starts a child task linked to the enclosing scope's cancellation and deadline tree, and the scope exits only after all child tasks have settled.

Tasks share the process heap and file descriptors. Access to shared mutable data requires synchronization. A task can block in `net` netpoll I/O, `task.sleep` / `time.sleep`, or `sys` syscalls while other tasks continue running and allocating, and pending I/O or sleeps wake immediately when the enclosing scope is cancelled or reaches its deadline. The collector stops running tasks at safepoints and traces the shadow stacks of running and blocked tasks.

Returning from `main` waits for all tasks to drain. The test runner waits for all tasks started by each test before reporting its result. An explicit `sys.exit` terminates the process immediately.

### 1.6 Program entry point

An executable starts in the root package's `fn main() void` or `fn main() error`. Returning from `fn main() void` or returning `nil` from `fn main() error` exits with status `0`. A non-`nil` error is reported to standard error using its `error()` method, followed by a newline, and the process exits with status `1`. An error-returning `main` can use `try` to propagate errors from other functions.

### 1.7 Local numeric declarations

Local `:=`, `var`, and `const` declarations infer their type from the initializer when no type is declared. Integer literals default to `i64` and floating-point literals to `f64` when there is no numeric type context. For example, `i := 0` binds an `i64` and `f := 0.0` binds an `f64`. A type annotation can supply a different type, as in `var n u64 = 4`, and a typed operand can supply the type of a new binding, as in `m := n + 1`. Function parameters and return types provide context for numeric literals passed as arguments or returned from a function.

### 1.8 Packages

Baf searches for `baf.toml` from the command's working directory up through its parents. The nearest manifest defines the project root. Its required top-level `name` string is the project's import prefix and can be a short name such as `myapp` or a qualified path such as `example.com/myapp`.

Each directory containing Baf source files is a package. In a project named `myapp`, `import "myapp/config"` loads the `config/` directory next to `baf.toml`. The exact import `"myapp"` names the root package. A nested manifest starts a separate project. Standard-library imports use paths such as `"fmt"` and `"net/http"`. Baf rejects relative imports and reports an ambiguous import when the standard library and a project or dependency provide the same package path.

The default import alias is the last component of the resolved directory. For example, `import "net/http"` binds `http`. Use an explicit alias if the directory name is a keyword, contains characters that are invalid in Baf identifiers, or conflicts with another import. The declaration `import tools "myapp/dev-tools"` binds `tools`.

The optional `[dependencies]` table maps exact repository paths to Git revisions.

```toml
name = "myapp"

[dependencies]
"example.com/acme/http_tools" = "1.0.0"
```

Quote each repository path so TOML treats the full path as one key. Baf prepends `https://` to obtain the Git URL. The revision must contain `baf.toml` at the repository root with a `name` equal to the dependency key. Baf matches dashes and underscores literally. A dashed import path can bind a Baf identifier with an explicit alias, such as `import http_tools "example.com/acme/http-tools"`.

The value can be an exact tag such as `1.0.0` or `v1.0.0`, a branch such as `main`, or a full commit hash. If a tag and branch share a name, the tag takes precedence. Use `refs/heads/main` to select a branch explicitly or `refs/tags/1.0.0` to select a tag explicitly. Baf fetches a dependency when an import needs it and reuses its checkout from the root project's `.baf/deps/` directory, even if the branch advances. Each project's source resolves imports against its own manifest, using the longest matching project or dependency prefix. To import a transitive dependency directly, declare it in your own manifest.

Pass a directory to `baf build` or `baf run` to include its ordinary source files, or pass a `.baf` file to build or run it on its own. `baf test` and `baf bench` also include `*.test.baf` files when given a directory. They default to the current directory and accept a single `.test.baf` file with its package's ordinary source files.

### 1.9 Tests and benchmarks

`baf test` runs `test_` functions. `baf bench` runs `bench_` functions declared as `fn bench_xxx(b *bench.B) void`, with `B` from the standard `"bench"` package. The runner invokes each benchmark with increasingly large values of `b.n` to measure about 100 ms of work, up to one billion iterations. Each invocation should perform the operation `b.n` times. Call `b.reset_timer()` after setup to exclude its timing and allocations.

Results show the benchmark name with the `bench_` prefix removed, followed by nanoseconds, bytes allocated, and allocations per operation. The allocation metrics use cumulative Baf heap accounting, including map backing tables, and count allocations even if they were reclaimed during the measurement.

---

## 2. Implementation Roadmap & Current Subset

### Phase 1 & Phase 2 (Implemented)
- **Lexical structure:** Automatic semicolon insertion (ASI), `//` and `/* */` comments, decimal/hex integers, floats, strings with escapes, `pub`, `extern`, `intrinsic`, `import`, `fn`, `type`, `struct`, `map`, `range`, `var`, `const`, `if`/`else`, `for`, `return`, `break`, `continue`, `true`, `false`, `nil`.
- **Types:** `void`, `bool`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `f32`, `f64`, `str`, `any`, pointers (`*T`), structs (`type ... struct { ... }`), slices (`[]T`), maps (`map[K]V`), and untyped `nil`.
- **Packages & Visibility:** Package `import` (project, dependency, and standard-library paths, grouped/aliased imports), multi-file packages, and strict cross-package `pub` visibility enforcement.
- **Standard Library:** `sys` (`syscall1`/`syscall3`/`syscall6`, `str_data_addr`, `slice_data_addr`, `write`, `write_bytes`, `exit`), `fmt` (`print(s str) void`, `println(s str) void`, `printf(format str, args ...any) void`, `sprintf(format str, args ...any) str`), `testing` (`testing.T` with `error` and `assert`).
- **Linking & Runtime:** Freestanding runtime (`no libc` / `no libstdc++`), native `_start` entry point, and direct static ELF linking via `ld.lld`/`ld`.
- **Builtins & Statements:** `len`, `cap`, `make`, `append`, `new`, `delete`, `v, ok := m[k]`, `for range` over slices/maps/strings, sound `&local` escape analysis (auto-boxing escaped locals onto the GC heap), and `xxx.test.baf` testing via `baf test`.
- **CLI:** `baf build`, `baf run`, `baf test`, and `baf bench` accept `--debug` and `--optimized` (`-O`). `baf build` supports `--emit-ir`. `baf check` checks the source, and `baf version` prints the compiler version.

### Upcoming Phases
- **Phase 3:** Generics (`<>`) with monomorphization (including method generics) and implicit interfaces (fat pointers `{type_info*, data*}`).
- **Phase 4:** Structured `task` scopes and M:N scheduler with integrated epoll netpoller and timer heap are implemented. Channels and `select` are planned.
- **Phase 5:** Expanded standard library (`fmt` variadics, `io`, `os`, `strings`, `slices`, `sync`) and DWARF debug info.
