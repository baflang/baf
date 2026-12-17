# The Baf Programming Language — Specification (v0.2)

**Baf** ([baflang.dev](https://baflang.dev)) is a statically typed, compiled, garbage-collected programming language with `PascalCase` types and `snake_case` values/functions, explicit `pub` visibility, explicit return types (including `void`), `<>` generics, implicit interfaces, compile-time reflection via attributes and `comptime`, structured concurrency (`task`), and an LLVM backend that produces freestanding static ELF executables on Linux.

---

## 1. Overview & Design Principles

| Aspect | Baf |
| :--- | :--- |
| **Visibility** | `pub` keyword (package-private by default) |
| **Naming convention** | `PascalCase` for types, `snake_case` for functions, variables, fields, packages |
| **Build profiles** | `debug` (`baf run` and `baf test`) and `optimized` (`baf build` and `baf bench`) |
| **Builtins** | `len`, `cap`, `new`, `make`, `append`, `delete`, `copy`, `panic`, `unbox<T>` |
| **Error & optional handling** | Built-in `error` interface, `try`, `catch`, and `or` |
| **Generics** | `<T>` on functions, types, methods, and interfaces via monomorphization |
| **Interfaces** | Implicit structural satisfaction (`error` built in; generic interfaces supported) |
| **Metaprogramming** | User-defined `attr` structs, `@Attr` annotations, `comptime if`, `comptime for` |
| **Concurrency** | Structured `task` scopes on an M:N scheduler with integrated netpoller & timer heap |
| **Memory management** | Precise shadow-stack mark-and-sweep GC with escape analysis |
| **Linking & runtime** | Freestanding runtime (`no libc`, `no libstdc++`), `_start` entry point, static `ld.lld` |
| **Testing & benchmarks** | `xxx.test.baf` (`test_` and `bench_` functions) |

---

## 2. Lexical Structure

### 2.1 Comments & Semicolons
- Line comments start with `//` and extend to the end of the line.
- Block comments are delimited by `/* ... */` (non-nesting).
- **Automatic Semicolon Insertion (ASI):** Semicolons are optional in source. The lexer inserts a semicolon at a newline after an identifier, numeric/string/char literal, `true`, `false`, `nil`, `map`, `return`, `break`, `continue`, `++`, `--`, `)`, `]`, `}`, `>`, or `>>`. Explicit `;` is accepted as a statement separator (for example in `for` headers and `if`/`switch` init clauses).

### 2.2 Identifiers & Keywords
Identifiers begin with an ASCII letter or `_`, followed by ASCII letters, digits, or `_`.

**Keywords:**
`import`, `pub`, `extern`, `intrinsic`, `fn`, `type`, `struct`, `interface`, `map`, `range`, `var`, `const`, `if`, `else`, `for`, `return`, `break`, `continue`, `switch`, `case`, `default`, `defer`, `attr`, `comptime`, `true`, `false`, `nil`, `try`, `catch`, `or` (and reserved keyword `baf`).

### 2.3 Literals
- **Integer literals:** Decimal (`42`) or hexadecimal (`0x2a`, `0XFF`). Default type is `i64` when no numeric type context is given.
- **Floating-point literals:** Decimal with fractional part and/or exponent (`3.14`, `1e-5`, `2.5E+3`). Default type is `f64` when no float type context is given.
- **String literals:** Double-quoted (`"hello\n"`) supporting escapes `\n`, `\r`, `\t`, `\\`, `\"`, and `\0`. Strings are immutable UTF-8/byte sequences of type `str`.
- **Character/byte literals:** Single-quoted (`'a'`, `'\n'`, `'\x08'`, `'\0'`). Represents a single byte; defaults to `u8` when no numeric type context is given.
- **Booleans & nil:** `true`, `false` (`bool`), and untyped `nil`.

### 2.4 Operators & Precedence
From lowest to highest binary precedence:
1. `||` (logical OR, short-circuiting)
2. `&&` (logical AND, short-circuiting)
3. `==`, `!=`, `<`, `<=`, `>`, `>=` (comparison)
4. `+`, `-`, `|`, `^` (additive & bitwise OR/XOR)
5. `*`, `/`, `%`, `<<`, `>>`, `&` (multiplicative, shifts, bitwise AND)
6. `catch`, `or` (error and fallback handling)

Unary prefix operators: `+`, `-`, `!`, `*` (dereference), `&` (address-of), `try`.
Postfix statement forms: `++`, `--`, and compound assignments `=`, `:=`, `+=`, `-=`, `*=`, `/=`, `%=`.

---

## 3. Types & Declarations

### 3.1 Built-in Types
- **Void:** `void` (valid only as a function/method return type)
- **Boolean:** `bool`
- **Signed integers:** `i8`, `i16`, `i32`, `i64`
- **Unsigned integers:** `u8`, `u16`, `u32`, `u64`
- **Floating-point:** `f32`, `f64`
- **String:** `str` (length-prefixed immutable string)
- **Dynamic:** `any`
- **Built-in interface:** `error` (`interface { error() str }`)

Builtin type names cannot be shadowed by user struct or interface declarations.

### 3.2 Composite & Reference Types
- **Pointers:** `*T`. Dereferenced with `*p`, field/method access auto-dereferences (`p.field`, `p.method()`). Taking `&local` is sound: escape analysis automatically boxes escaped locals onto the GC heap.
- **Slices:** `[]T`. Dynamic view over a contiguous GC-managed backing array (`[]T{1, 2, 3}`, `make([]T, len)` or `make([]T, len, cap)`). Supports indexing `s[i]`, slicing `s[low:high]`, `s[:high]`, `s[low:]`, `s[:]`, `len(s)`, `cap(s)`, `append(s, x, ...)`, and `copy(dst, src)`.
- **Maps:** `map[K]V`. Hash map keyed by any `comparable` type (`bool`, numeric types, `str`, `*T`). Supports literals `map[str]i64{"a": 1}`, `make(map[K]V)` or `make(map[K]V, cap_hint)`, indexing `m[k]`, comma-ok lookup `v, ok := m[k]`, fallback `m[k] or default_val`, `len(m)`, and `delete(m, k)`.
- **Structs:** `type Name struct { ... }`. Value types; zero-initialized when fields are omitted in struct literals `Name{field: val}` or positional `Name{v1, v2}`.
- **Interfaces:** `type Name interface { ... }`. Fat pointer `{type_info*, data*}` supporting implicit structural satisfaction.
- **Functions & Closures:** `fn(A, B) R` or `fn(A, B) (R1, R2)`. Zero value is `nil`.
- **Multiple Return Tuples:** `(T1, T2, ...)` in function/method return positions.

### 3.3 Type Conversions
Explicit type conversions use call syntax: `i64(x)`, `f64(n)`, `u8(c)`, `any(v)`, `str(byte_slice)`, and `[]u8(s)`. Numeric conversions convert between any numeric types. `str([]u8)` and `[]u8(str)` convert between strings and byte slices.

### 3.4 Visibility (`pub`)
Every top-level declaration (`fn`, `type`, `var`, `const`) and every struct field is **package-private** by default. Prefixing with `pub` exports the declaration or field to other packages:

```baf
pub type User struct {
    pub id i64
    secret str
}

pub fn greet(u *User) void { ... }
```

### 3.5 Variable & Constant Declarations
- Top-level `var name T`, `var name T = expr`, `var name = expr`, and `const name [T] = expr`.
- Local `var` and `const` declarations follow the same syntax.
- Short local declaration `x := expr` (and multi-target `a, b := pair()`).
- Integer literals default to `i64` (`u8` for character literals) and floating-point literals default to `f64` when no numeric type context is present. A type annotation (`var n u64 = 4`), typed operand (`m := n + 1`), parameter type, or return type provides numeric literal context.

---

## 4. Functions, Methods & Closures

### 4.1 Functions & Methods
All functions and methods declare an explicit return type (use `void` for no return value; multiple returns use `(T1, T2)`):

```baf
fn add(a i64, b i64) i64 {
    return a + b
}

fn swap<A, B>(a A, b B) (B, A) {
    return b, a
}

fn (u *User) rename(name str) void {
    u.name = name
}
```

- Calling a method on a value or pointer auto-takes the address or auto-dereferences the receiver as needed when addressable.
- Bound method values (`u.rename`, `rect.area`) produce first-class `fn(...)` values that capture the receiver.
- `extern fn` declares an external C-ABI symbol provided by the runtime or linked object; `intrinsic fn` declares a compiler intrinsic (used in `std/fmt`, `std/sys`, and `std/task`).

### 4.2 Closures
Arrow closures support explicit or inferred parameter and return types:

```baf
double := x => x * 2
add := (a, b i64) => a + b
worker := () error => {
    return nil
}
```

Captured variables are shared by reference using GC-managed capture cells when mutated or when they outlive the enclosing frame.

### 4.3 Program Entry Point
An executable starts in the root package's `fn main() void` or `fn main() error`. Returning from `fn main() void` or returning `nil` from `fn main() error` exits with status `0`. A non-`nil` error is printed to standard error using its `error()` method followed by a newline, and the process exits with status `1`. An error-returning `main` can use `try` to propagate errors.

---

## 5. Control Flow

- **`if` / `else`:** Optional init statement (`if x, ok := m[k]; ok { ... }`), no parentheses required around condition.
- **`for`:**
  - Infinite loop: `for { ... }`
  - Condition loop: `for cond { ... }`
  - Three-clause loop: `for i := 0; i < n; i++ { ... }`
  - Range loop over slices, maps, or strings: `for i, v := range items { ... }` or `for k := range m { ... }` (use `_` to ignore key or value).
- **`switch`:**
  - Value switch with optional init: `switch tag { case 1, 2: ... default: ... }`
  - Tagless switch: `switch y := x * 2; { case y < 0: ... default: ... }`
  - Cases do **not** fall through implicitly. `break` exits the `switch` (or enclosing `for` if outside `switch`); `continue` continues the enclosing `for` loop.
  - `comptime if` and `comptime for` are supported inside `switch` to generate `case` clauses at compile time.
- **`defer`:** `defer call_expr(...)` schedules a function or method call to execute in LIFO order when the enclosing function returns (before the return completes). Arguments are evaluated when `defer` executes.

---

## 6. Generics, Interfaces & Dynamic `any`

### 6.1 Generics
Type parameters use angle brackets `<T>` on functions, structs, methods, and interfaces:

```baf
type Box<T> struct {
    value T
}

fn (b *Box<T>) transform<U>(f fn(T) U) Box<U> {
    return Box<U>{value: f(b.value)}
}

fn contains<T comparable>(items []T, target T) bool { ... }
```

- Constraints on type parameters may be omitted (unconstrained), `comparable`, `any`, or an interface type (including a parameterized generic interface such as `Mapper<T>`).
- Generic functions, types, and methods are **monomorphized** at compile time.
- Nested generic closing delimiters (`Box<Box<i64>>`) are parsed without whitespace ambiguity.
- Type arguments on generic calls are inferred from arguments when possible and can be supplied explicitly (`identity<i64>(42)`).

### 6.2 Implicit Interfaces
Interfaces define a set of method signatures. Any concrete type (or pointer type) implementing all required methods satisfies the interface implicitly without an `implements` clause:

- **Method generics + implicit interfaces rule:** Generic methods use static dispatch only and do **not** participate in implicit interface satisfaction. Non-generic methods (including non-generic methods on a generic type such as `Box<i64>`) participate in implicit interface satisfaction.
- Generic interfaces (`type Mapper<T> interface { map_val(x T) T }`) are supported.
- Interface-to-interface widening (assigning a richer interface such as `io.ReadWriter` to `io.Reader`) is supported, preserving `nil` interfaces.
- Interface values can be compared against `nil` and against other interface values in `switch` / `==` (e.g., `err == io.eof()`).

### 6.3 Dynamic Values (`any`) & `unbox<T>`
`any` can hold a value of any storable Baf type. Assignment to `any` and explicit conversion `any(v)` preserve the source type identity.

```baf
payload := map[str]any{"msg": "foo", "code": 4}
code, ok := unbox<i64>(payload["code"])
```

- `unbox<T>(v)` returns `(T, bool)`. It succeeds when the stored runtime type is exactly `T`; on failure it returns the zero value of `T` and `false`.
- The zero value of `any` is `nil`. A typed `nil` (such as `any(var p *Item = nil)`) retains its type and can be unboxed to `*Item`, while `v == nil` is `false` for a typed `nil` and `true` for an untyped `nil`.
- Package-level `any` initializers accept compile-time values and `nil`. Boxing a non-pointer value at runtime can allocate.

---

## 7. Error Handling (`try`, `catch`, `or`)

Baf uses explicit error values via the built-in `error` interface:

```baf
type error interface {
    error() str
}
```

- **`try expr`:** Evaluates `expr` (which must have type `error` or a tuple ending in `error`). If the error is non-`nil`, `try` immediately returns from the enclosing function, propagating the error (and zero values for any leading return values). Otherwise it unwraps the non-error value(s) (or `void` if `expr` has type `error`). The enclosing function's return type must end in `error`.
- **`expr catch [err] { ... }`:** Handles an `error` or tuple ending in `error`. If the error is non-`nil`, binds it to `err` (if provided) and executes the handler block. If the success type is non-`void`, the `catch` block must diverge (`return`, `break`, `continue`, or `panic`).
- **`expr or fallback` / `expr or { ... }`:** Handles fallible non-`error` expressions:
  - Map lookup `m[k] or fallback`
  - Pointer `p or fallback` (triggers when `p == nil`)
  - Boolean `cond or { ... }` (triggers when `cond == false`, yields `void`)
  - Comma-ok tuple `(T, bool)` such as `find_box(flag) or default_box` (triggers when `ok == false`, unwraps `T`)
  - A block fallback must diverge when the unwrapped type is non-`void`. `or` expressions may be chained (e.g., `m1[k] or m2[k] or 0`).

---

## 8. Compile-Time Metaprogramming & Attributes

### 8.1 Attributes (`attr`)
User-defined attributes are declared as `attr type Name struct { ... }`:

```baf
pub attr type Field struct {
    pub name       str
    pub omit_empty bool
    pub skip       bool
}

pub type Account struct {
    @Field{name: "account_id"}
    pub id i64
}
```

- Attribute struct fields must be compile-time-constant-storable types (`bool`, numeric types, `str`, or nested structs of those types) and cannot be generic.
- `@Attr{...}` or `@pkg.Attr{...}` annotations attach compile-time struct values to `struct` declarations and `struct` fields. Duplicate attributes of the same type on the same target are rejected.

### 8.2 `comptime` Constructs & Builtins
- **`comptime if cond { ... } else { ... }`:** Evaluates `cond` at compile time and only typechecks/emits the taken branch.
- **`comptime for f := range fields_of<T>() { ... }`:** Unrolls the loop over the fields of struct `T` at compile time. For each field binding `f`:
  - `f.name` (`str`) — field name
  - `f.is_pub` (`bool`) — whether the field is `pub`
  - `f.has_attr<A>()` (`bool`) — whether field `f` carries attribute `A`
  - `f.attr<A>()` (`A`) — attribute value (or zero value if absent)
  - `f.get(v)` — reads the field value from struct value or pointer `v`
  - `f.ptr(v)` — returns a pointer `*FieldType` to the field of addressable `v` or `*T`
- **Type predicates (compile-time `bool`):**
  `is_bool<T>()`, `is_signed<T>()`, `is_unsigned<T>()`, `is_int<T>()`, `is_float<T>()`, `is_string<T>()`, `is_struct<T>()`, `is_slice<T>()`, `is_map<T>()`, `is_ptr<T>()`, `is_interface<T>()`, `is_same<T, U>()`, `implements<T, I>()`, `has_attr<T, A>()`, `type_attr<T, A>()` (returns `A`).
- **Type extractors (valid in type positions):**
  `elem_of<T>` (element type of pointer `*E` or slice `[]E`), `key_of<T>` (key type of `map[K]V`), and `val_of<T>` (value type of `map[K]V`).

---

## 9. Built-in Functions

| Builtin | Signature / Behavior |
| :--- | :--- |
| `len(x)` | Returns length (`i64`) of `str`, `[]T`, or `map[K]V`. |
| `cap(s)` | Returns capacity (`i64`) of slice `[]T`. |
| `new(T)` | Allocates a zero-initialized `T` on the GC heap and returns `*T`. |
| `make(T, ...)` | Allocates `[]T` (`make([]T, len)` or `make([]T, len, cap)`) or `map[K]V` (`make(map[K]V)` or `make(map[K]V, cap)`). |
| `append(s, x...)` | Appends one or more elements to slice `s` and returns the resulting slice. |
| `copy(dst, src)` | Copies elements from `src` (`[]T` or `str` when `dst` is `[]u8`) into `dst` and returns element count (`i64`). |
| `delete(m, k)` | Removes key `k` from map `m` (`void`). |
| `panic(v)` | Terminates with a runtime panic (`str`, `error`, numeric, `bool`, or `nil`). |
| `unbox<T>(a)` | Unboxes `any` to `(T, bool)`. |

Note: Baf has no `print` or `println` keyword/builtin; use `fmt.print`, `fmt.println`, `fmt.printf`, `fmt.sprintf`, or `sys.write`. `fmt.printf` and `fmt.sprintf` validate literal format strings (`%s`, `%d`, `%u`, `%x`, `%X`, `%f`, `%g`, `%t`, `%v`, flags, width, precision, `%%`) against argument types at compile time.

---

## 10. Memory Management & Garbage Collection

- Baf uses a **precise shadow-stack mark-and-sweep garbage collector** with parallel collection support across scheduler worker threads.
- Heap allocations (`new(T)`, slices, maps, boxed interfaces/closures/`any`, and escaped locals) carry exact `BafTypeDesc` pointer-offset or trace-hook metadata computed from LLVM's target `DataLayout`, with interior-pointer range tracking for sub-slices and field pointers.
- Functions holding heap pointers maintain a stack-allocated `BafGcFrame` linked into a per-task root stack, making stack scanning 100% precise without conservative scanning.

---

## 11. Structured Concurrency (`task`)

Structured concurrency in `task` runs child tasks inside lexical scopes (`task.scope`, `task.with_timeout`, `task.with_deadline`, `task.supervise`, `task.shield`) on Baf's M:N task scheduler with an integrated Linux epoll netpoller and timer heap.

- `s.spawn(() error => ...)` launches a child task linked to the enclosing scope's cancellation and deadline tree; the scope exits only after all child tasks have settled.
- `task.scope` is fail-fast: the first non-`nil` child error cancels sibling tasks and is returned. `task.supervise` isolates child errors while propagating parent cancellation. `task.shield(d, ...)` runs cleanup in an uncancelled scope bounded by duration `d`.
- Tasks share the process heap and file descriptors; synchronize shared mutable state with `sync` (`Mutex`, `RWMutex`, `WaitGroup`, `Once`, `AtomicI64`, `AtomicU64`, `AtomicBool`).
- Blocking `net` I/O and `task.sleep` / `time.sleep` yield the worker thread and wake immediately on cancellation or deadline expiration. The collector coordinates tasks at safepoints and traces the shadow stacks of running and blocked tasks.
- Returning from `main` waits for all tasks to drain. The `baf test` runner waits for all tasks started by each test before reporting results. Calling `sys.exit` or `os.exit` terminates the process immediately.

---

## 12. Packages, Manifest (`baf.toml`) & Dependencies

Baf searches for `baf.toml` from the command's working directory up through its parent directories. The nearest manifest defines the project root. Its required top-level `name` string sets the project's import prefix (e.g. `"myapp"` or `"example.com/myapp"`).

- Each directory containing `.baf` files is a package. In a project named `myapp`, `import "myapp/config"` loads `config/` next to `baf.toml`, and `import "myapp"` names the root package. A nested `baf.toml` starts a separate project.
- Standard-library imports use paths such as `"fmt"` and `"net/http"`. Relative imports are rejected, and ambiguous paths colliding with `std` are reported as errors.
- Default import alias is the last path component (e.g., `import "net/http"` binds `http`). Explicit aliases (`import tools "myapp/dev-tools"`) resolve conflicts, hyphens, or keyword names.
- Optional `[dependencies]` in `baf.toml` maps repository paths to Git tags, branches, or full commit hashes:

```toml
name = "myapp"

[dependencies]
"example.com/acme/http_tools" = "1.0.0"
```

Baf prepends `https://` to fetch Git dependencies on demand into `.baf/deps/` at the root project. Each dependency must contain `baf.toml` at its root with matching `name`. If a tag and branch share a name, the tag takes precedence; use `refs/heads/...` or `refs/tags/...` to disambiguate.

---

## 13. Standard Library (`std/`)

The Baf standard library is implemented in Baf (bridging to `runtime/` via `extern fn` or `intrinsic fn` where OS/GC primitives are required):

| Package | Summary |
| :--- | :--- |
| `fmt` | `print`, `println`, compile-time-checked `printf` and `sprintf` |
| `io` | `Reader`, `Writer`, `Closer`, `ReadWriter`, `ReadCloser`, `WriteCloser`, `ReadWriteCloser`, `eof()`, `copy`, `copy_n`, `read_all`, `read_full`, `write_string` |
| `os` | Files (`File`, `open`, `create`, `open_file`, `read_file`, `write_file`), `stdin`/`stdout`/`stderr`, directories (`read_dir`, `mkdir`, `mkdir_all`, `remove`, `remove_all`, `rename`, `stat`, `exists`), temp files/dirs, env (`getenv`, `lookup_env`, `setenv`, `unsetenv`, `environ`), `args`, `getwd`, `chdir`, `getpid`, `exit` |
| `strings` | `Builder`, `Reader`, `compare`, `contains`, `index`, `index_byte`, `last_index_byte`, `has_prefix`, `has_suffix`, `trim_space`, `trim_prefix`, `trim_suffix`, `to_lower`, `to_upper`, `equal_fold`, `split`, `split_n`, `cut`, `join`, `repeat` |
| `bytes` | `Buffer`, `equal`, `index`, `index_byte`, `contains`, `has_prefix`, `has_suffix`, `trim_space`, `split`, `join` |
| `strconv` | `itoa`, `atoi`, `parse_i64`, `parse_u64`, `parse_f64`, `parse_bool`, `format_i64`, `format_u64`, `format_f64`, `format_bool`, `append_i64`, `append_u64`, `append_f64` |
| `slices` | Generic `contains`, `clone`, `map`, `filter`, and in-place O(n log n) `sort_func` |
| `math` | `pi`, `e`, `abs`, `sqrt`, `trunc`, `floor`, `ceil`, `round`, `is_nan`, `is_inf`, `is_finite` |
| `errors` | `errors.new(msg str) error` |
| `time` | `Duration`, `Time`, `now`, `monotonic_now`, `unix`, `sleep`, `since`, `until`, formatting & calendar helpers |
| `sync` | `Mutex`, `RWMutex`, `WaitGroup`, `Once`, `AtomicI64`, `AtomicU64`, `AtomicBool` |
| `task` | `Scope`, `scope`, `with_timeout`, `with_deadline`, `supervise`, `shield`, `sleep`, `canceled`, `check_canceled`, `err_canceled`, `err_deadline_exceeded`, `is_canceled`, `is_deadline_exceeded` |
| `json` | `marshal`, `marshal_string`, `unmarshal`, `unmarshal_string`, `decode<T>`, `parse`, `valid`, streaming `Encoder`/`Decoder`, `Value`, `Marshaler`/`Unmarshaler`, `@json.Field` attributes |
| `bufio` | Buffered `Reader` (`read`, `read_byte`, `peek`, `read_slice`, `read_line`) and `Writer` (`write`, `write_byte`, `write_string`, `flush`) |
| `net` | TCP `listen`/`dial`, `Listener`, `Conn`, `TCPAddr`, `lookup_ip`, `dial_tls`, `TLSConfig` (DNS/TLS use an embedded Go helper on Linux 5.4+) |
| `net/http` | `Server`, `ServeMux` (method routes, `{name}` and `{path...}` wildcards), `Handler`, `handler_func`, `ServerRequest`, `ResponseWriter`, `Header`, `Client`, `get`, `post`, status constants |
| `net/url` | `URL`, `parse`, `Values`, `parse_query`, `path_escape`/`path_unescape`, `query_escape`/`query_unescape` |
| `crypto/rand` | `rand.fill(buf []u8) error` via Linux `getrandom` |
| `sys` | Low-level Linux syscalls (`syscall1`, `syscall3`, `syscall6`), `write`, `write_bytes`, `exit`, `str_data_addr`, `slice_data_addr` |
| `testing` | `testing.T` (`error`, `assert`) for `test_` functions in `*.test.baf` |
| `bench` | `bench.B` (`b.n`, `b.reset_timer()`) for `bench_` functions in `*.test.baf` |

---

## 14. Tooling, Build Profiles, Tests & Benchmarks

### 14.1 Build Profiles & CLI
- **`debug`** (`--debug`): Targets a generic CPU (`CodeGenOptLevel::None`, `-O0`). Default for `baf run` and `baf test`.
- **`optimized`** (`--optimized` / `-O`): Targets the host CPU (`OptimizationLevel::O3`, `CodeGenOptLevel::Aggressive`). Default for `baf build` and `baf bench`.
- **Commands:**
  - `baf build <path> [-o <out>] [--debug | --optimized | -O] [--emit-ir]`
  - `baf run <path> [--debug | --optimized | -O]`
  - `baf test [path] [--debug | --optimized | -O]`
  - `baf bench [path] [--debug | --optimized | -O]`
  - `baf check <path> [--overlay [--hover-info]]`
  - `baf resolve-import <import-path>`
  - `baf version`

Pass a directory to compile the package, or pass a single `.baf` file to compile it standalone. `baf test` and `baf bench` default to `.` and also include `*.test.baf` files.

The package loader includes ordinary files alongside files that match the build target. For example, `sys.baf` is shared, `sys.linux.baf` is shared by Linux targets, and `numbers.linux_x86_64.baf` and `numbers.linux_aarch64.baf` supply different syscall numbers. Target-specific tests put the target before `.test.baf`, as in `sys.linux_aarch64.test.baf`. An explicitly named file for a different target produces an error.

Recognized OS suffixes are `linux`, `darwin`, and `windows`, each optionally followed by `_x86_64` or `_aarch64`. Baf builds native executables on Linux x86-64 and AArch64. The runtime assumes 4 KiB memory pages.

### 14.2 Tests & Benchmarks
- `baf test` runs `fn test_xxx(t *testing.T) void` functions.
- `baf bench` runs `fn bench_xxx(b *bench.B) void` functions, scaling `b.n` to target ~100 ms (up to one billion iterations). Call `b.reset_timer()` after setup to exclude setup time and allocations. Results report elapsed nanoseconds, bytes allocated, and allocations per operation using cumulative Baf heap accounting.

---

## 15. Future / Planned Features
- Typed channels and `select` on the `task` scheduler
- DWARF debug info emission in LLVM codegen
- User-defined variadic functions (beyond `intrinsic fn`)
