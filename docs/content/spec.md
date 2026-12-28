+++
title = "Language Specification"
description = "The Baf Programming Language Specification: lexical structure, types, generics, interfaces, errors, comptime, GC, task scheduler, and CLI."

[[sidebar]]
title = "Specification"
links = [
  { url = "#overview", title = "1. Overview & Principles" },
  { url = "#lexical", title = "2. Lexical Structure" },
  { url = "#types", title = "3. Types & Declarations" },
  { url = "#functions", title = "4. Functions & Closures" },
  { url = "#control", title = "5. Control Flow" },
  { url = "#generics", title = "6. Generics, Interfaces & any" },
  { url = "#errors", title = "7. Error Handling" },
  { url = "#comptime", title = "8. Attributes & comptime" },
  { url = "#builtins", title = "9. Built-in Functions" },
  { url = "#gc", title = "10. Memory & GC" },
  { url = "#tasks", title = "11. Task Scheduling" },
  { url = "#packages", title = "12. Packages & baf.toml" },
  { url = "#tooling", title = "13. Tooling & Profiles" },
  { url = "#planned", title = "14. Planned Features" },
]
+++

# The Baf Language Specification

<p class="lead">
Canonical specification matching <code>SPEC.md</code> in the repository root.
</p>

## 1. Overview & Design Principles {#overview}

<div class="table-wrap">

| Aspect | Baf |
| --- | --- |
| **Visibility** | `pub` keyword (package-private by default) |
| **Naming convention** | `PascalCase` for types; `snake_case` for functions, variables, fields, packages |
| **Build profiles** | `debug` (`baf run`, `baf test`) and `optimized` (`baf build`, `baf bench`) |
| **Builtins** | `len`, `cap`, `new`, `make`, `append`, `grow`, `shrink`, `delete`, `copy`, `panic`, `unbox<T>` |
| **Error & optional** | Built-in `error` interface, `try`, `catch`, and `or` |
| **Generics** | `<T>` on functions, types, methods, interfaces via monomorphization |
| **Interfaces** | Implicit structural satisfaction (non-generic methods participate) |
| **Metaprogramming** | `attr type` structs, `@Attr` annotations, `comptime if`, `comptime for` |
| **Concurrency** | Structured task scopes on an M:N scheduler with an epoll netpoller and timer heap |
| **GC & Linking** | Concurrent mark-and-sweep GC; freestanding static ELF from a built-in linker |

</div>

## 2. Lexical Structure {#lexical}

- **Comments:** Line comments `// ...` and non-nesting block comments `/* ... */`.
- **ASI:** Automatic semicolon insertion at newlines after identifiers, literals, `true`, `false`, `nil`, `map`, `return`, `break`, `continue`, `++`, `--`, `)`, `]`, `}`, `>`, and `>>`.
- **Keywords:** `import`, `pub`, `extern`, `intrinsic`, `fn`, `type`, `struct`, `interface`, `map`, `range`, `var`, `const`, `if`, `else`, `for`, `return`, `break`, `continue`, `switch`, `case`, `default`, `defer`, `attr`, `comptime`, `true`, `false`, `nil`, `try`, `catch`, `or`, and reserved `baf`.
- **Literals:** Decimal/hex integers (default `i64`), floats with optional exponent (default `f64`), strings with `\n \r \t \\ \" \0 \xHH`, raw strings in backquotes (no escapes, may span lines), and single-quoted byte literals `'a'`, `'\x08'` (default `u8`).
- **Operator precedence (low to high):** `||` \< `&&` \< `== != < <= > >=` \< `+ - | ^` \< `* / % << >> &` \< `catch or`.

## 3. Types & Declarations {#types}

- **Built-in types:** `void` (return only), `bool`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `f32`, `f64`, `str`, `any`, and `error` (`interface { error() str }`). Builtin type names cannot be shadowed.
- **Composites:** Pointers `*T` (with sound `&local` escape analysis), fixed-length arrays `[N]T` (inline values, copied on assignment), slices `[]T`, maps `map[K]V` (comparable `K`), structs, interfaces, function types `fn(A) B`, and multi-return tuples `(T1, T2)`.
- **Struct equality:** `==` compares structs field by field when every field is `comparable`; such structs can also be map keys and `switch` values.
- **Struct literals:** `Name{field: v}` names each field it sets; omitted fields are zeroed and `Name{}` is the zero value. Positional `Name{v1, v2}` is an error (slice, array and map literals stay positional). Where the expected type is one struct type (element, key or value of a composite literal, field, call argument, return value, typed declaration or assignment), `{field: v}` without the name means the same literal of that type. An expected slice type works the same way: `{a, b}` means `[]T{a, b}`, and `{}` is an empty slice. So does an expected array type: `[][2]str{{"a", "b"}}`. Map literals always write their type. With no expected type, or one that is `any`, an interface, a pointer or a type parameter still being inferred, it is an error. `&{...}` is never inferred.
- **Conversions:** Call syntax `i64(x)`, `f64(n)`, `any(v)`, `str(bytes)`, and `[]u8(s)`.
- **Visibility:** Top-level declarations (`fn`, `type`, `var`, `const`) and struct fields are package-private unless prefixed with `pub`.
- **Package-level initializers:** That of a `const` is a constant expression. That of a `var` can also call functions, as in `var random = rand.seeded(42)`. It runs during the build with the limits of an [`attr fn`](#comptime), so it cannot do I/O, start tasks or use package-level variables, and a panic in it is a compile-time error.

## 4. Functions, Methods & Closures {#functions}

Functions and methods declare explicit return types. Methods support value or pointer receivers with auto-deref / auto-addressing on addressable receivers, and bound method expressions (`obj.method`) yield first-class function values. Arrow closures (`x => x * 2`, `() error => { ... }`) capture mutated outer bindings by reference via GC capture cells.

The last parameter can be variadic: `fn join(sep str, parts ...str) str` accepts any number of `str` arguments and receives them as `[]str`, or `nil` when there are none. Spread an existing slice with `join(", ", ...names)` to pass it as is, without copying. `append(s, ...t)` appends a whole slice, and `fmt.printf(format, ...args)` forwards a `[]any`.

Executables start in root package `fn main() void` or `fn main() error`.

## 5. Control Flow {#control}

- `if [init;] cond { ... } else { ... }`
- `for { ... }`, `for cond { ... }`, `for init; cond; post { ... }`, and `for k, v := range iterable { ... }`
- `switch [init;] [tag] { case ...: ... default: ... }` — no implicit fallthrough; supports `comptime if` and `comptime for` clauses.
- `switch type [init;] [v :=] x { case T: ... case I, nil: ... default: ... }` — runs the first case listing the dynamic type of an interface or `any` value; an interface case matches types that implement it. In a case that lists one type, `v` has that type.
- `defer call(...)` — LIFO execution on function return; arguments evaluated at the `defer` site. A panic runs deferred calls only inside `task.contain`.

## 6. Generics, Interfaces & `any` {#generics}

- **Monomorphization:** Generic functions, structs, and methods `<T>` compile to specialized code; constraints may be unconstrained, `comparable`, `ordered` (numbers and `str`), `number`, `integer`, `float`, `any`, or an interface. Numeric literals take the type that the other arguments of a call give a type parameter.
- **Implicit interfaces:** Fat pointers `{type_info*, data*}`. Generic methods use static dispatch only and do not satisfy interface methods; non-generic methods on generic types (e.g. `Box<i64>`) do participate. Interface-to-interface widening preserves `nil` and the dynamic type, and does not allocate.
- **`any` & `unbox<T>`:** Preserves exact source type identity. `unbox<T>(v)` returns `(T, bool)` (zero value + `false` on mismatch) for an interface or `any` value `v`; an interface `T` succeeds when the dynamic type implements it. Typed `nil` retains its type and unboxes cleanly.

## 7. Error Handling {#errors}

- `try expr` unwraps `error` or `(T..., error)`, propagating non-`nil` errors from an error-returning function.
- `try for v := range seq { ... }` ranges over a push iterator that returns `error` (`iter.TrySeq<V>`, `iter.TrySeq2<K, V>`) and propagates its error. An error the body returns takes precedence.
- `expr catch [err] { ... }` handles non-`nil` errors inline (must diverge if unwrapped type is non-`void`).
- `expr catch fallback` drops a non-`nil` error and has the value of `fallback` instead: `strconv.atoi(s) catch 8080`. A struct literal needs parentheses, `catch (Point{x: 1})`.
- `expr or fallback` / `expr or { ... }` handles map lookups `m[k]`, nil pointers `*T`, `bool`, and `(T..., bool)` tuples.

## 8. Attributes & `comptime` {#comptime}

- `attr type Name struct { ... }` declares compile-time attribute structs (fields can be `bool`, numeric, `str`, enums, arrays, slices, maps, interfaces, functions, pointers to structs, and structs of these).
- Attach attributes with a call of an `attr fn`, `@name(...)` or `@pkg.name(...)`, or with a literal, `@Attr{...}` or `@pkg.Attr{...}`, on structs, enums, type aliases and struct fields. An alias passes its attributes to the struct fields declared directly with it; a field's own attribute of the same type wins.
- `attr fn name(...) A { ... }` declares a function that makes an attribute at compile time, attached with `@name(...)`. Its optional type parameter is the annotated type, and `panic("reason")` in it is a compile-time error at the annotation. It runs during the build and can call ordinary functions, but not do I/O, start tasks or use package-level variables.
- An attribute can hold functions, such as `@custom(email => ...)`, whose bodies are ordinary code that runs at run time, and pointers made with `&T{...}`, which give each annotation a variable that lasts for the whole program.
- `comptime if` and `comptime for f := range fields_of<T>()` expand at compile time, exposing `f.name`, `f.is_pub`, `f.has_attr<A>()`, `f.attr<A>()`, `f.get(v)`, and `f.ptr(v)`.
- `comptime for a := range f.attrs()` and `comptime for a := range attrs_of<T>()` visit every attribute of a field or type in order, each as a constant of its own type.
- Predicates: `is_bool`, `is_signed`, `is_unsigned`, `is_int`, `is_float`, `is_string`, `is_struct`, `is_slice`, `is_map`, `is_ptr`, `is_interface`, `is_same`, `implements`, `has_attr`, `type_attr`.
- Type accessors: `elem_of<T>`, `key_of<T>`, `val_of<T>`.

## 9. Built-in Functions {#builtins}

`len`, `cap`, `new`, `make`, `append`, `grow`, `shrink`, `copy`, `delete`, `panic`, and `unbox<T>`.

## 10. Memory Management & GC {#gc}

Concurrent, non-moving mark-and-sweep GC with exact `BafTypeDesc` pointer maps of heap objects computed from the target's data layout, interior-pointer tracking, conservative scanning of stacks and registers, and pauses at task safepoints.

## 11. Task Scheduling {#tasks}

The runtime multiplexes tasks onto worker threads with an M:N scheduler, a Linux epoll netpoller, and a timer heap. Returning from `main` waits for all tasks to drain. The `baf test` runner waits for each test's tasks before reporting results.

## 12. Packages, `baf.toml` & Dependencies {#packages}

The nearest ancestor `baf.toml` sets the project root and import prefix (`name`). The last path element of `name` also names the executable `baf build` produces for the root package (§13). An optional top-level `baf` string (e.g. `baf = "0.0.1"`) sets the minimum compiler version for the project or dependency; `0.0.0` builds skip the comparison while still validating the format. Optional `[dependencies]` map Git repository paths to tags, branches, or commit hashes, fetched into `.baf/deps/` at the commits in `baf.lock`, which belongs in version control. The root project's `baf.toml` decides the version of a dependency; otherwise it is the newest that any dependency asks for within one major version. Relative imports are disallowed.

Optional `[build]` and `[gc]` tables apply to the program being built. Only the root project's `baf.toml` counts: dependencies are compiled into its binary, so their tables are ignored.

`[replace]` maps the name of a dependency to a directory that is used in its place, relative to `baf.toml` or absolute. It
also applies to indirect dependencies, and only the root project's table counts.

<div class="table-wrap">

| Setting | Values | Effect |
| --- | --- | --- |
| `[build] strip` | `true` / `false` (default) | `baf build` leaves out DWARF debug info, which gdb and panic stack traces need. Panics still print their message and location. `--strip` / `--no-strip` override it for one build; `baf run`, `test` and `bench` never strip. |
| `[gc] goal` | Percent (default `100`) or `"off"` | Heap growth over the live heap before a collection finishes; 100 lets the heap reach about twice its live size. `"off"` leaves only the memory limit to start collections. |
| `[gc] memory_limit` | Bytes, a size such as `"512MiB"` or `"2GB"`, or `"off"` (default) | Soft cap on committed heap memory: the collector paces harder as it approaches, but a larger live heap still gets room to allocate. |

</div>

`[gc]` values are compiled in as the collector's starting settings. At run time, `BAF_GC_GOAL` and `BAF_MEMORY_LIMIT` override them in the same forms, and `gc.set_goal` / `gc.set_memory_limit` override both.

## 13. Tooling, Build Profiles & Testing {#tooling}

- `baf get` fetches, adds and upgrades dependencies, and `baf tidy` removes those that nothing needs. `--locked` makes `get`, `build`, `run`, `test`, `bench` and `check` fail if `baf.lock` does not match `baf.toml`.
- `baf new <name>` creates a project directory with `baf.toml`, a runnable `main.baf` and a `.gitignore`. It accepts a single package name and fails if the destination already exists. The names `fmt`, `baf.toml` and `main.baf` are reserved for the starter's import and files.
- `--debug`: generic CPU, `-O0` (default for `baf run`, `baf test`).
- `--optimized` / `-O`: all optimizations (default for `baf build` with a generic CPU and `baf bench` with the host CPU).
- `--cpu <cpu>`: select the target CPU for `baf build`, `baf run`, `baf test`, or `baf bench` (`generic`, `native`, or a CPU name such as `x86-64-v2` or `x86-64-v3`).
- `baf test` runs `test_` functions in `*.test.baf` files. `baf bench` runs `bench_` functions in `*.bench.baf` files and supports existing benchmarks in `*.test.baf`.
- `baf build`, `baf run` and `baf check` take a package directory or a single `.baf` file, defaulting to `.`.
- `baf build -o <out>` sets the executable's path. Without `-o` it goes in the working directory, named after the last element of `name` in `baf.toml` for the project root (`example.com/you/tool` → `tool`), the directory for other packages (`cmd/server` → `server`), or the file stem for a single file (`hello.baf` → `hello`), falling back to `a.out`. `baf.toml` has no output-path setting.
- `baf test` and `baf bench` search the working directory or the given directory recursively, skipping hidden subdirectories, directory symlinks, and nested projects. An explicit suite file selects a single file's suite. `baf test` runs as many packages at a time as there are CPUs, or `--jobs` of them.

## 14. Future / Planned Features {#planned}

- DWARF debug info emission
