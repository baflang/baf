# The Baf Programming Language — Specification (v0.2)

**Baf** ([baflang.dev](https://baflang.dev)) is a statically typed, compiled, garbage-collected programming language with `PascalCase` types and `snake_case` values/functions, explicit `pub` visibility, explicit return types (including `void`), `<>` generics, implicit interfaces, compile-time reflection via attributes and `comptime`, structured concurrency, and an LLVM backend that produces freestanding static ELF executables on Linux.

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
| **Metaprogramming** | User-defined `attr` structs, `@Attr` annotations, `attr fn`, `comptime if`, `comptime for` |
| **Concurrency** | Structured task scopes on an M:N scheduler with integrated netpoller & timer heap |
| **Memory management** | Concurrent mark-and-sweep GC with escape analysis |
| **Linking & runtime** | Freestanding runtime (`no libc`, `no libstdc++`), `_start` entry point, built-in static linker |
| **Testing & benchmarks** | `xxx.test.baf` (`test_` functions), `xxx.bench.baf` (`bench_` functions) |

---

## 2. Lexical Structure

### 2.1 Comments & Semicolons
- Line comments start with `//` and extend to the end of the line.
- Block comments are delimited by `/* ... */` (non-nesting).
- **Trailing commas:** Comma-separated parameter, argument, return type, generic parameter/argument, and composite literal lists may have a trailing comma. Multiline lists use trailing commas.
- **Automatic Semicolon Insertion (ASI):** Semicolons are optional in source. The lexer inserts a semicolon at a newline after an identifier, numeric/string/char literal, `true`, `false`, `nil`, `map`, `return`, `break`, `continue`, `++`, `--`, `)`, `]`, `}`, `>`, or `>>`. Explicit `;` is accepted as a statement separator (for example in `for` headers and `if`/`switch` init clauses).

### 2.2 Identifiers & Keywords
Identifiers begin with an ASCII letter or `_`, followed by ASCII letters, digits, or `_`.

**Keywords:**
`import`, `pub`, `extern`, `intrinsic`, `fn`, `type`, `struct`, `interface`, `map`, `range`, `var`, `const`, `if`, `else`, `for`, `return`, `break`, `continue`, `switch`, `case`, `default`, `defer`, `attr`, `comptime`, `true`, `false`, `nil`, `try`, `catch`, `or` (and reserved keyword `baf`). `enum` is a keyword only directly after the name in a `type` declaration.

### 2.3 Literals
- **Integer literals:** Decimal (`42`) or hexadecimal (`0x2a`, `0XFF`). Default type is `i64` when no numeric type context is given.
- **Floating-point literals:** Decimal with fractional part and/or exponent (`3.14`, `1e-5`, `2.5E+3`). Default type is `f64` when no float type context is given.
- **String literals:** Double-quoted (`"hello\n"`) supporting escapes `\n`, `\r`, `\t`, `\\`, `\"`, `\0`, and `\xHH`, which is the byte with that hexadecimal value. Strings are immutable UTF-8/byte sequences of type `str`.
- **Raw string literals:** Text between backquotes (`` `\d+"x"` ``) is taken as it is written, without escapes. It may span several lines, including their line breaks, and cannot contain a backquote.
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

`<`, `<=`, `>` and `>=` apply to two operands of the same numeric type or to two `str` values. Strings order lexicographically by unsigned byte value, and a string orders before any longer string it is a prefix of, matching `strings.compare`.

`&` takes the address of an addressable operand (a variable, field, slice element or element of an addressable array). `&Name{...}` is also allowed: it allocates a new `Name` initialized from the literal and yields `*Name`, the same as `new(Name)` followed by assigning each field. Escape analysis keeps it on the stack when the pointer does not outlive the function.
Postfix statement forms: `++`, `--`, and compound assignments `=`, `:=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`. `x op= y` stores `x op y` in `x` and evaluates `x` once (see [Evaluation Order](#25-evaluation-order)); the bitwise and shift forms require an integer operand.

### 2.5 Evaluation Order
Expressions are evaluated from left to right, in every build profile:

- The operands of an operator, the function or receiver of a call and then its arguments, a base and then its indexes, the elements and fields of a literal, and the values of a `return` are evaluated in the order in which they are written. Precedence decides what belongs together, not what comes first: `f() + g() * h()` calls `f`, then `g`, then `h`.
- `&&`, `||`, `or` and `catch` evaluate their right side only if they need it.
- A variable, field or element is read when evaluation reaches it, and a call further to the right does not change what was read. If `x` is 1 and `inc()` adds 1 to `x` and returns it, `x + inc() + x` is `1 + 2 + 2`.
- An operation that panics does so when it is reached, before anything to the right of it is evaluated.
- `target = value` first evaluates the parts of the target, such as a pointer, a base and an index, and checks them. Then it evaluates the value, and then it stores. A key is added to a map only when its value is stored: `m[k] = len(m)` stores the length without a new `k`, and an assignment to an entry of a `nil` map panics after the value was evaluated.
- `x op= y` evaluates the parts of `x`, then `y`, and only then reads `x`. So `x += f()` keeps what `f` itself assigns to `x`, while `x = x + f()` reads `x` before the call and overwrites it.
- `a, b = x, y` first evaluates and checks the parts of all targets, as for a single one, and then all of the values. Only then does it store the values, from left to right. So `a, b = b, a` swaps, `i, s[i] = 1, v` stores `v` at the old `i`, and if an index is out of range, nothing is stored.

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
- **Arrays:** `[N]T`. A fixed-length sequence of `N` elements stored inline, with no header or heap allocation of its own. `N` is a non-negative integer constant expression, such as `[4]u8` or `[Rows * Cols]f64`. Arrays are values: they are zero-initialized, and assignment, argument passing and returning copy every element. Literals `[3]i64{1, 2}` list leading elements and zero the rest. Supports indexing `a[i]` (bounds-checked at runtime; a constant out-of-range index is a compile-time error), `len(a)` (a constant), `for i, v := range a` (over a copy taken when the loop starts), `&a[i]`, and slicing `a[low:high]`, which needs an addressable array and shares its storage. Arrays whose element type is `comparable` can be compared with `==` and `!=`, used in `switch`, used as map keys (with float elements compared by bits in maps, as scalar float keys are), and satisfy the `comparable` constraint. Arrays cannot appear in `extern` signatures. Elements may hold garbage-collected references (`str`, pointers, slices, maps, interfaces, functions), up to 4096 of them in one array value; a larger table of references needs a slice. A local variable larger than 16 KiB lives on the heap.
- **Slices:** `[]T`. Dynamic view over a contiguous GC-managed backing array (`[]T{1, 2, 3}`, `make([]T, len)` or `make([]T, len, cap)`). Supports indexing `s[i]`, slicing `s[low:high]`, `s[:high]`, `s[low:]`, `s[:]`, `len(s)`, `cap(s)`, `append(s, x, ...)`, `grow(s, n)`, and `copy(dst, src)`.
- **Maps:** `map[K]V`. Hash map keyed by any `comparable` type (`bool`, numeric types, enums, `str`, `*T`, arrays of comparable elements, and structs whose fields are all comparable). Supports literals `map[str]i64{"a": 1}`, `make(map[K]V)` or `make(map[K]V, cap_hint)`, indexing `m[k]`, comma-ok lookup `v, ok := m[k]`, fallback `m[k] or default_val`, `len(m)`, `grow(m, n)`, `shrink(m)`, and `delete(m, k)`. In a `map[str]V`, a lookup or `delete` whose key is written `str(b)` with `b` a byte slice reads `b` in place instead of copying it; assigning `m[str(b)] = v` still copies the key.
- **Structs:** `type Name struct { ... }`. Value types. A struct literal names each field it sets, `Name{field: val, other: val}`; omitted fields are zero-initialized and `Name{}` is the zero value. Positional literals such as `Name{v1, v2}` are a compile-time error, so reordering or inserting fields never silently changes what a literal means. (Slice, array and map literals stay positional: `[]i64{1, 2}`.) Fields are stored in declared order, each at its natural alignment, matching the target's C struct layout. `@unsafe.packed()` removes the padding.
  - **Equality:** a struct whose fields are all `comparable` is `comparable` too: `==` and `!=` compare it field by field, a `switch` can test it, and it can be a map key. A slice, map or function field, at any depth, rules this out.
  - **Context-typed literals:** where the expected type of an expression is a single struct, slice or array type, the type may be left out: `{field: val}` or `{}` for a struct, `{a, b}` or `{}` for a slice or array. The literal means exactly `Name{...}`, `[]T{...}` or `[N]T{...}` for that type, with the same field, zero-value, visibility and compile-time-constant rules, so a struct literal must name its fields too, `{}` for a slice is an empty slice, not `nil`, and an array literal may have fewer elements than the array but not more. The expected type comes from a slice, array or map literal's element, key or value type (`[]Point{{x: 1, y: 2}, {x: 3}}`, `map[str]Point{"a": {x: 1}}`), a struct field (`Line{from: {}, to: {x: 3, y: 4}}`), a call argument (`draw({x: 1, y: 2})`, including `append` and a generic function's parameter once the other arguments have fixed its type), a returned value or tuple slot (`return {x: 1}, nil`), a declared variable or constant type (`var p Point = {x: 1}`), and an assignment target (`p = {x: 1}`, `s.origin = {}`). Slices and arrays are inferred in the same places (`print({"Bob", "Sam"})`, `[][]i64{{1, 2}, {}}`, `[][2]str{{"a", "b"}}`). A variadic parameter `...T` expects each argument to be a `T`, so a list for it is spread: `sum(...{1, 2})`. Anywhere else, including `x := {...}`, an expected type that is `any`, an interface, a pointer, a map or any other type that is not a struct, slice or array, or a generic type parameter that only the literal could decide, is a compile-time error: write the type. `&{...}` is never inferred: write `&Name{...}`. A `{` that begins a statement opens a block, and in an `if`, `for` or `switch` header `{` opens the body, just as `Name{...}` is not allowed there.
- **Interfaces:** `type Name interface { ... }`. Fat pointer `{type_info*, data*}` supporting implicit structural satisfaction.
- **Enums:** `type Name enum [T] { a, b = 4, c }` and `type Name<A, ...> enum { ... }`. A closed set of named integer values, stored as the backing integer type `T`. Without `T`, the backing type is the smallest unsigned type that holds every value, or the smallest signed type when one is negative. Variants are separated by newlines or commas; a variant without `= value` takes the previous value plus one, starting at 0. Values are integer constant expressions that fit `T`, must be distinct, and one must be 0, which is the enum's zero value. `pub` on the type exports its variants. See [Design: enums](design/enums.md).
  - A variant is written `Name.a`, `Name<T>.a`, `pkg.Name.a`, `pkg.Name<T>.a`, or `.a` where the expected type is a single enum type: a declared variable or constant, an assignment, a call argument, a returned value, a composite literal element or key, the other operand of `==` or `!=`, and a `switch` case. Variants are compile-time constants.
  - **Payloads:** `type Value enum { null, number(f64), items([]Value) }`. A variant may carry one value of a given type. Such an enum takes no backing type or explicit values; it is a value type holding a tag and the largest payload, and its zero value is its first variant with a zero payload. `Value.number(1.5)` or `.number(1.5)` makes one, and `Value.null` or `.null` is a variant without a payload. In a `switch`, `case .number(n):` matches the variant and binds its payload to `n` in that case; it must be the case's only pattern. `case .number:` or `case .number(_):` matches without binding. An enum with payloads can be compared with `==` and `!=` and is `comparable` (usable as a map key and in `comparable` constraints) when every payload type is `comparable` (comparing tags and then payloads; in maps, float payloads compare by bits as scalar float keys do). It cannot hold its own type in place (use a pointer, slice or map).
  - An enum is a distinct type, not an integer: it has no arithmetic, ordering, bitwise or `++`/`--` operators, cannot index, and does not take integer literals. Values of the same enum compare with `==` and `!=`, and integer-backed enums are `comparable`, so they can be map keys. `i64(e)` (any numeric type) converts an enum to its value. `Name(x)` converts a constant integer `x` that is one of the variants, checked at compile time. `enum_from<Name>(x)` converts a runtime integer `x` of any plain integer type to `(Name, bool)`, returning the zero value and `false` if `x` does not match any variant (checking exact numeric value without truncation). In `any` or an interface, an enum keeps its own dynamic type, distinct from its backing type.
  - **Methods & reflection:** Enums may declare value- or pointer-receiver methods (including generic methods and methods on generic enums) and satisfy interfaces implicitly, using the same package-ownership and visibility rules as structs. A method name may not match a variant name. Every enum value also provides a built-in `e.name() str` returning the active variant's identifier (constant-evaluated when `e` is a compile-time constant); a user-defined `name` method shadows the built-in.
  - **Generic enums:** Both integer-backed and payload enums may declare type parameters (`type Option<T> enum { none, some(T) }`) with the same constraints as structs and are monomorphized per instantiation. In-place recursion checks run on each instantiated type.
- **Functions & Closures:** `fn(A, B) R` or `fn(A, B) (R1, R2)`. Zero value is `nil`.
- **Type aliases:** `type Name = T` and `type Name<A, ...> = T`. An alias names the same type as `T` (it does not create a distinct type). Aliases may be exported with `pub`, respect package visibility, support the same generic parameter constraints as structs and interfaces, and cannot shadow builtins or form cycles. The standard `iter` package defines `iter.Seq<V> = fn(fn(V) bool) void`, `iter.Seq2<K, V> = fn(fn(K, V) bool) void`, and the fallible `iter.TrySeq<V> = fn(fn(V) bool) error` and `iter.TrySeq2<K, V> = fn(fn(K, V) bool) error`.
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
- No code runs before `main`, so the compiler evaluates package-level initializers. That of a `const` must be a compile-time value. These are:
  - literals, and `nil` for a declared type or struct field that accepts it
  - names of functions
  - constants declared earlier in the package or exported by an imported package
  - struct literals whose fields are compile-time values, except values stored in non-`nil` interface or `any` fields
  - enum variants, and those with a payload that is a compile-time value, such as `Value.number(1.5)`, with the same exception for interface and `any` payloads
  - numeric conversions, `unsafe.size_of<T>()`, and `unsafe.align_of<T>()`
  - unary `+`, `-`, and `!`, and binary operators applied to compile-time values. Integer operations wrap as they do at runtime. Division by zero and negative shifts are errors.
- The initializer of a package-level `var` can also be any other expression, such as a function call, which then runs during the build. The program starts with the result, and can change the variable and what it refers to like any other:

  ```baf
  var random = rand.seeded(42)
  var ages = map[str]i64{"ann": 31}
  var word = regexp.compile("^[a-z]+$") catch err { panic(err.error()) }
  pub var err_missing = errors.new("missing")
  ```

  - It can call the functions that an [`attr` function](#8-compile-time-metaprogramming--attributes) can call, with the same limits: no I/O, clock, random numbers from the system, tasks, or `extern` functions. `time.now()` is an error, for example.
  - It cannot read package-level variables or take their address, also not in a function that it calls. It can use constants, those that it names itself only if they are declared earlier. So initializers do not depend on their order.
  - The functions that it calls can be declared later. They can read the attributes of any type, which the initializer cannot do itself for a type of the same package or a generic one.
  - A panic, an out-of-range index and the like, and code that runs for too long or uses too much memory are errors at the initializer.
  - The result cannot hold a closure or bound method, or an object that points to itself.
  - The `catch` or `or` block of an initializer must end in `panic`, since there is no function to return from.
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
- **Variadic parameters:** the last parameter of a function, method, interface method, or closure can be written `name ...T`. It accepts any number of `T` arguments, and the function receives them as `[]T`. A call with no variadic arguments passes `nil`. To pass an existing slice as the variadic arguments, spread it with `...` before the last argument: `sum(...nums)`. The function then receives that slice itself, not a copy, and the call cannot pass other variadic arguments. The type of a variadic function is written `fn(...T)` and differs from `fn([]T)`. `extern` functions cannot be variadic. `fmt.printf` and `fmt.sprintf` accept a spread `[]any`, as in `fmt.printf(format, ...args)`, so a variadic function can pass its arguments on.

```baf
fn join(sep str, parts ...str) str { ... }

join(", ", "a", "b")   // parts is []str{"a", "b"}
join(", ")             // parts is nil
join(", ", ...names)   // parts is names
```
- Bound method values (`u.rename`, `rect.area`) produce first-class `fn(...)` values that capture the receiver.
- `extern fn` declares an external C-ABI symbol provided by the runtime or a linked object. `intrinsic fn` declares a function implemented by the compiler and is reserved for the standard library.
- `extern "name" fn` declares a function of the library `name`, such as `"c"` for the C library or `"sqlite3"`. It takes and returns only numbers, `bool`, pointers, and structs that wrap one of these. The collector ignores pointers to memory it did not allocate, so a pointer to an empty struct type (`type Database struct {}`) makes a type-safe handle. A program that can reach a call of such a function is linked with the library and the C library, dynamically unless `[link]` says otherwise (§12). It cannot start tasks, whose threads the C library does not know; the compiler rejects the combination. All other programs stay free of the C library.
- `extern "js" fn` connects a program for the web (§13.1) with JavaScript. Without a body, it declares a JavaScript function that the program calls; with a body, it defines a function that JavaScript calls. Both take and return numbers, `bool`, `str`, `[]u8` and `*js.Value`, or return nothing, and Baf can give JavaScript functions of these. JavaScript sees numbers, booleans, strings and `Uint8Array`s; text and bytes are copied. A number that the type cannot hold is a `TypeError`, and an `i64` or `u64` that a JavaScript number cannot hold exactly is a `RangeError`. An exception from a JavaScript function is a panic in Baf, which `task.contain` can contain, and a panic that nothing contains is an exception in JavaScript and ends the program. Other targets reject programs with such functions.
- `extern "js" fn name(x T) R = "code"` is a JavaScript function whose code is part of the program: one expression, which can use the parameters and global names. A raw string can hold several lines. The compiler copies the code into the JavaScript file that it writes and does not check it, so that a mistake in it only shows when JavaScript loads that file. In an `async` function the expression can use `await`.
- `*js.Value` of the package `js` stands for any JavaScript value, such as an object or an element of a page, and `nil` for `null` and `undefined`. These functions can take and return it. The JavaScript value stays in use until the collector finds that nothing refers to the `js.Value`. Two pointers can stand for the same value; `same` compares the values.
- JavaScript can get Baf functions: as arguments of its functions, such as `handler fn(*js.Value) void`, and as results of those that it calls. It sees a JavaScript function, or `null` for `nil`, that checks its arguments like any other. While JavaScript has a function, it gets the same one for the same Baf function value, so that `removeEventListener` finds it. What a function captures stays in use until JavaScript has freed the function. A parameter `handler async fn(*js.Value) void` gives JavaScript a function that returns a promise, and only then can the Baf function wait. A Baf function cannot take a function of JavaScript, except as a `*js.Value`.
- `extern "js" async fn` is for functions that take time. Without a body, the JavaScript function can return a promise, and a call in Baf waits for its value; a promise that is rejected is a panic. With a body, JavaScript gets a promise of the result, and only then can the function, and all that it calls, wait. Waiting in a function that JavaScript calls without `async` is a panic. `main` can always wait. While a call waits, JavaScript goes on and can make other calls, which run in between: each has its own cancel scopes and task-local values, but they share package variables. `async` is a keyword only directly before `fn`.
- `asm fn name(params) R { "line" ... }` defines a function with the C calling convention whose body is assembly, one string literal per line. It counts as a `runtime` function. `asm` is reserved for the standard library and is a keyword only directly before `fn`.
- `runtime fn` declares a function that is safe to call inside the allocator, collector, and scheduler. It never allocates, emits a write barrier, or pauses for garbage collection, and it can only call other `runtime` functions. The compiler rejects operations that break these rules, including implicit allocations such as captured variables, closures, and interface conversions. A local whose address is taken stays in the stack frame, so its address must not outlive the call; the compiler rejects returning it. Panics are allowed. On `extern runtime fn`, the modifier is a promise about the external implementation. `runtime` is reserved for the standard library, and it is a keyword only directly before `fn`.
- The standard library's `runtime` package is part of every program without an import. There, an `extern fn` with a body defines the C-ABI symbol that it names.

### 4.2 Closures
Arrow closures support explicit or inferred parameter and return types:

```baf
double := x => x * 2
add := (a, b i64) => a + b
worker := () error => {
    return nil
}
```

Captured variables are shared by reference using GC-managed capture cells when mutated or when they outlive the enclosing frame. Each round of a loop has its own loop variables (see [Control Flow](#5-control-flow)).

### 4.3 Program Entry Point
An executable starts in the root package's `fn main() void` or `fn main() error`. Returning from `fn main() void` or returning `nil` from `fn main() error` exits with status `0`. A non-`nil` error is printed to standard error using its `error()` method followed by a newline, and the process exits with status `1`. An error-returning `main` can use `try` to propagate errors.

---

## 5. Control Flow

- **`if` / `else`:** Optional init statement (`if x, ok := m[k]; ok { ... }`), no parentheses required around condition.
- **`for`:**
  - Infinite loop: `for { ... }`. A function can end with one that no `break` leaves, without a `return` after it
  - Condition loop: `for cond { ... }`
  - Three-clause loop: `for i := 0; i < n; i++ { ... }`
  - Range loop over slices, arrays, maps, strings, plain integers (`for range n`, `for i := range n`, producing `0..n-1` of the type of `n` and running 0 times when `n <= 0`), or push iterator functions (`fn(fn() bool) void`, `fn(fn(V) bool) void`, `fn(fn(K, V) bool) void`, such as `iter.Seq<V>` and `iter.Seq2<K, V>`): `for range items { ... }`, `for k := range items { ... }`, or `for k, v := range items { ... }` (use `_` to ignore key or value). For push iterators, at most as many iteration variables as the `yield` callback's parameters are allowed; `break` stops iteration (`yield` returns `false`), `continue` requests the next item (`yield` returns `true`), `return` and `try` exit the enclosing function after the iterator returns, and `defer` runs when the enclosing function returns. Ranging over a `nil` iterator, calling `yield` after it returned `false`, after the loop exited, or re-entrantly while the loop body is running panics at run time. Push iterators are not allowed in `runtime fn`.
  - Fallible range loop over a push iterator that returns `error`, such as `iter.TrySeq<V>` or `iter.TrySeq2<K, V>`: `try for v := range seq { ... }`, with the same variable forms and body semantics as above. If the iterator returns a non-`nil` error, the enclosing function returns it as `try` does (see [§7](#7-error-handling-try-catch-or)), with zero values for any leading results. This includes an error returned after `break`, and it replaces the result of a `return` in the body whose error is `nil`. A non-`nil` error returned from the body by `return` or `try` takes precedence, and the iterator's error is dropped. Deferred calls run after the result is decided. The iterator must return `error`; a plain `for` over such an iterator is a compile error. `try for` does not handle errors from calls in the body. See [Design: fallible push iterators](design/fallible-iterators.md).
  - Loop variables: each round of a loop has its own variables, so a closure or pointer made in one round keeps to the variables of that round. This holds for the variables of a range loop and for those that the first clause of a three-clause loop declares.
    - Assigning to the variable of a range loop does not change which rounds follow.
    - A round of a three-clause loop starts with copies of the variables as the previous round left them, made before the post statement runs. So the body can change the variables for the rounds that follow, but what a closure does to them after its round does not affect the loop.
  - The operand of `range` is evaluated once, before the loop. A range loop over a slice runs as often as the slice was long then, and reads each element when its round begins.
  - Range loops over maps visit the entries in no particular order, which can differ from one loop or run to the next. The key and value are copies, made when a round begins. The body can change the map:
    - Assigning to a key that is in the map is safe. Each entry is still visited once, and a round that comes later sees the new value.
    - Deleting any key is safe. An entry that is deleted before its round is not visited.
    - Adding a key, `grow` and `shrink` can make the loop skip entries or visit them again, including those that were there before. Collect what to add, and add it after the loop.
- **`switch`:**
  - Value switch with optional init: `switch tag { case 1, 2: ... default: ... }`
  - Tagless switch: `switch y := x * 2; { case y < 0: ... default: ... }`
  - Type switch: `switch type v := x { case *File: ... case error, Stringer: ... case nil: ... default: ... }` tests the dynamic type of `x`, which must have an interface type or `any`. See [Type switches](#64-type-switches).
  - A value switch on an enum must list every variant, or have a `default` case. Its cases must be variants of that enum, each listed once. A switch that lists every variant counts as handling every value, so one whose cases all return ends its function.
  - Cases do **not** fall through implicitly. `break` exits the `switch` (or enclosing `for` if outside `switch`); `continue` continues the enclosing `for` loop.
  - `comptime if` and `comptime for` are supported inside `switch` to generate `case` clauses at compile time.
- **`defer`:** `defer call_expr(...)` schedules a function or method call to execute in LIFO order when the enclosing function returns (before the return completes). Arguments are evaluated when `defer` executes. A panic runs deferred calls only if `task.contain` contains it.

---

## 6. Generics, Interfaces & Dynamic `any`

### 6.1 Generics
Type parameters use angle brackets `<T>` on functions, structs, enums, methods, interfaces, and type aliases:

```baf
type Box<T> struct {
    value T
}

fn (b *Box<T>) transform<U>(f fn(T) U) Box<U> {
    return Box<U>{value: f(b.value)}
}

fn contains<T comparable>(items []T, target T) bool { ... }
```

- Constraints on type parameters may be omitted (unconstrained), one of the built-in constraints below, `any`, or an interface type (including a parameterized generic interface such as `Mapper<T>`).

  | Constraint | Types it allows |
  | :--- | :--- |
  | `comparable` | Types that `==` applies to and that can be map keys |
  | `ordered` | Types that `<` applies to: integers, floats and `str` |
  | `number` | Integers and floats |
  | `integer` | `i8` to `i64` and `u8` to `u64` |
  | `float` | `f32` and `f64` |

  `ordered`, `number`, `integer` and `float` have this meaning only as constraints, and an interface or alias of that name in the same package hides them. Enums satisfy none of the four.
- Generic functions, types, and methods are **monomorphized** at compile time.
- Nested generic closing delimiters (`Box<Box<i64>>`) are parsed without whitespace ambiguity.
- Type arguments on generic calls are inferred from arguments when possible and can be supplied explicitly (`identity<i64>(42)`).
- Arguments made only of numeric literals take the type that the other arguments give a type parameter, wherever they stand: for `x` of type `u8`, both `min(x, 3)` and `min(3, x)` are of type `u8`. If there are only literals, the type is `f64` when the constraint is `float` or one of them is a floating-point literal, and otherwise that of the first (`i64`, or `u8` for a character).

### 6.2 Implicit Interfaces
Interfaces define a set of method signatures. Any concrete type (or pointer type) implementing all required methods satisfies the interface implicitly without an `implements` clause:

- **Method generics + implicit interfaces rule:** Generic methods use static dispatch only and do **not** participate in implicit interface satisfaction. Non-generic methods (including non-generic methods on a generic type such as `Box<i64>`) participate in implicit interface satisfaction.
- Generic interfaces (`type Mapper<T> interface { map_val(x T) T }`) are supported.
- Interface-to-interface widening (assigning a richer interface such as `io.ReadWriter` to `io.Reader`) is supported, preserving `nil` interfaces. Widening, and converting an interface value to `any`, keep the value's dynamic type and do not allocate.
- Interface values can be compared against `nil` and against other interface values in `switch` / `==` (e.g., `err == io.eof()`). Two non-`nil` values are equal when their dynamic types are identical and their values are equal, however each was converted.
- `unbox<I>(v)` and `switch type` test at run time whether the dynamic type of an interface or `any` value implements another interface `I`. A private method counts only when the test is made in the package that declares it, as for a conversion at compile time.

### 6.3 Dynamic Values (`any`) & `unbox<T>`
`any` can hold a value of any storable Baf type. Assignment to `any` and explicit conversion `any(v)` preserve the source type identity.

```baf
payload := map[str]any{"msg": "foo", "code": 4}
code, ok := unbox<i64>(payload["code"])
```

- `unbox<T>(v)` returns `(T, bool)`. `v` may have any interface type or `any`. For a non-interface `T`, it succeeds when the dynamic type of `v` is exactly `T`. For an interface `T`, it succeeds when the dynamic type implements `T`, and the result holds the same dynamic type and value. A `nil` `v` never succeeds. On failure it returns the zero value of `T` and `false`.
- It is a compile-time error when `unbox<T>` can never succeed: when `v` has an interface type that a non-interface `T` does not implement. Instances of generic code are exempt.
- The zero value of `any` is `nil`. A typed `nil` (such as `any(var p *Item = nil)`) retains its type and can be unboxed to `*Item`, while `v == nil` is `false` for a typed `nil` and `true` for an untyped `nil`.
- A package-level `any` constant accepts [compile-time values](#35-variable--constant-declarations) and `nil`. Boxing a non-pointer value at runtime can allocate.

### 6.4 Type Switches
`switch type` runs the first case that lists the dynamic type of a value:

```baf
switch type v := x {
case nil:
    fmt.println("nothing")
case *File:
    v.close()                    // v is *File
case Marshaler:
    data := try v.marshal_json() // v is Marshaler
case i64, u64:
    // v has the type of x
default:
    // v has the type of x
}
```

- `x` must have an interface type or `any`. The form `switch type x { ... }` binds no variable, and an init statement may come first: `switch type r := open(); v := r { ... }`.
- A case lists types, `nil`, or both. A non-interface type matches exactly that dynamic type. An interface type matches when the dynamic type implements it. `nil` matches only a `nil` value; a typed `nil` pointer matches its own type.
- Cases are tested in order and the first match runs. In a case that lists one type, `v` has that type. In a case that lists several, in a `nil` case, and in `default`, `v` has the type of `x`.
- It is a compile-time error to list a type twice, to list `nil` twice, to list a non-interface type that `x` can never hold, or to list a non-interface type after an interface case that it implements. Instances of generic code are exempt, so `case T:` may coincide with another case.
- Otherwise a type switch behaves like a value switch: cases do not fall through, `break` exits it, and `comptime if` / `comptime for` can generate cases.

---

## 7. Error Handling (`try`, `catch`, `or`)

Baf uses explicit error values via the built-in `error` interface:

```baf
type error interface {
    error() str
}
```

- **`try expr`:** Evaluates `expr` (which must have type `error` or a tuple ending in `error`). If the error is non-`nil`, `try` immediately returns from the enclosing function, propagating the error (and zero values for any leading return values). Otherwise it unwraps the non-error value(s) (or `void` if `expr` has type `error`). The enclosing function's return type must end in `error`.
- **`try for ... range seq { ... }`:** Ranges over a push iterator that returns `error` and propagates that error. See [§5](#5-control-flow).
- **`expr catch [err] { ... }`:** Handles an `error` or tuple ending in `error`. If the error is non-`nil`, binds it to `err` (if provided) and executes the handler block. If the success type is non-`void`, the `catch` block must diverge (`return`, `break`, `continue`, or `panic`).
- **`expr catch fallback`:** Has the value of `fallback` if the error is non-`nil`, such as `strconv.atoi(s) catch 8080`, and drops the error. `fallback` is only evaluated in that case. It must be assignable to the success type, or a call of `panic`; an `expr` of type `error` alone has no value to replace, so it takes a block or `panic`. Fallbacks may be chained: `f() catch g() catch 0`. A name directly before `{` is that of the error, so a struct literal needs parentheses: `f() catch (Point{x: 1})`.
- **`expr or fallback` / `expr or { ... }`:** Handles fallible non-`error` expressions:
  - Map lookup `m[k] or fallback`
  - Pointer `p or fallback` (triggers when `p == nil`)
  - Boolean `cond or { ... }` (triggers when `cond == false`, yields `void`)
  - Comma-ok tuple `(T, bool)` such as `find_box(flag) or default_box` (triggers when `ok == false`, unwraps `T`)
  - A block fallback must diverge when the unwrapped type is non-`void`. `or` expressions may be chained (e.g., `m1[k] or m2[k] or 0`).

An error can carry another error, its cause, through a public `unwrap() error` method. `errors.wrap(err, msg)` adds context this way. `errors.join(errs...)` combines several errors into one that carries them all through `unwrap_all() []error`. `errors.is(err, target)` and `errors.as<T>(err)` search the chain of causes, including every joined error, in order and depth first. `try` and `catch` pass an error on unchanged, and `switch type err` tests only the outermost error, so use `errors.as` to find a wrapped type. See [design/errors.md](design/errors.md).

---

## 8. Compile-Time Metaprogramming & Attributes

### 8.1 Attributes (`attr`)
User-defined attributes are declared as `attr type Name struct { ... }`. A library normally offers `attr fn` functions (below) that make it, as the standard library does with `@json.rename("id")`. It makes the type public if other packages have a use for reading it, as with `f.attr<json.Field>()`, and otherwise keeps it private:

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

- The fields of an attribute struct can have the types `bool`, `str`, function types, numeric types, pointers to structs, and structs of these. The struct can be generic: `@Check<str>{...}`.
- `@Attr{...}` or `@pkg.Attr{...}` annotations attach compile-time struct values to `struct`, `enum` and type alias declarations (generic ones included), to `struct` fields, and to non-generic methods (including non-generic methods on generic structs and enums) and their parameters, but not to individual enum variants. Duplicate attributes of the same type on the same target are rejected. Parameter attributes are declaration metadata only: they do not change the function's type, cannot be shared across grouped parameter names (`a, b T`), and are not allowed on free functions, generic methods, interface methods, `extern`, `intrinsic`, `asm`, or `attr` functions.
- Attributes on a type alias are added to each struct field or non-variadic method parameter declared directly with that alias, since the alias itself names the same type as its target:

  ```baf
  @valid.Email{}
  @valid.Len{max: 254}
  pub type EmailAddr = str

  pub type User struct {
      pub email EmailAddr // carries Email and Len
  }
  ```

  A field lists the attributes of its alias before its own. When both have an attribute of the same type, only the field's own remains, in its own place; in a chain of aliases, the one nearest the field wins in the same way. The attributes do not carry through `[]EmailAddr`, `*EmailAddr` or a type argument, and `has_attr<EmailAddr, A>()`, `type_attr<EmailAddr, A>()` and `attrs_of<EmailAddr>()` see only those of the target type.
- **Attribute functions:** `attr fn name(...) A { ... }` declares a function that returns an `attr` struct `A`, and `@name(...)` or `@pkg.name(...)` attaches the value that the call returns, computed at compile time. It then counts as an attribute of type `A` like any other, including for duplicates.

  ```baf
  pub type TextRule enum { req, min(i64), max(i64) }

  pub attr fn text<T>(rules ...TextRule) Text {
      comptime if !is_string<T>() {
          panic("only works on str")
      }
      t := Text{}
      for _, r := range rules {
          switch r {
          case .min(n): t.min = n
          case .max(n): t.max = n
          case .req: t.req = true
          }
      }
      return t
  }

  pub type User struct {
      @text(.min(3), .max(32), .req)
      pub name str
      @text(.min(3)) // error: '@text' on type 'i64': only works on str
      pub age i64
  }
  ```

  - Arguments follow the rules of an ordinary call, so variants, `{...}` literals, variadic and spread arguments work. They can use constants but not package-level variables.
  - The function may take one type parameter. `@name(...)` sets it to the annotated type: the type of the field or parameter, the declared struct or enum, or the target of the alias. Its constraint is checked too. An ordinary call gives it explicitly, `text<str>(.req)`.
  - `panic(message)` with a `str` rejects the use: the message is reported as a compile-time error at the annotation.
  - The function runs during the build and can call any ordinary function, including those of other packages, with pointers, maps, closures, `append` and `defer` working as at run time. A library can so check an argument with the code that uses it later:

    ```baf
    pub attr fn regexp(pattern str) Regexp {
        _ = re.compile(pattern) catch err { panic(err.error()) }
        return Regexp{pattern: pattern}
    }

    @regexp("[a-z") // error: '@regexp': regexp: unclosed character class at byte 4
    ```

  - It cannot use package-level variables, start tasks, do I/O, print, make system calls, call an `extern` function outside those that `std/strings` and `std/regexp` need, or format floats. What the body of the `attr` function does itself is reported where it is declared, or for a generic one, when it is instantiated. What a function it calls does is reported at the annotation, with the calls that led there, and only if that code is reached.
  - The attributes of a package are collected before its functions can see them, so code that runs for one cannot use `has_attr`, `type_attr`, `attrs_of` or the attribute members of a field on a type of that package or on a generic type.
  - Out-of-range indexes, nil pointers, division by zero, a panic in a called function, and code that runs for too long, nests too deeply or uses too much memory are errors at the annotation.
  - The result is stored in the program with everything it refers to: objects, slices, maps, enum payloads and interface values. Slices of one array still share it, and pointers into an object or array still point there. The tables of maps are built before `main` runs, since hashes differ in every run of a program. The result cannot hold a closure or bound method made by the function, or an object that points to itself.
  - It can return a function that it was given, and make objects with `&T{...}`, as described below.
  - An `attr` function cannot be a method, `extern`, `intrinsic` or `runtime`, and cannot return an attribute the compiler acts on, which only `std` has functions for, such as `@unsafe.packed()` and those of `std/hint`. At run time it can be called like any other function.
- **Functions in attributes:** a value of an attribute can hold a function, given by name or as a lambda. The lambda is stored at compile time and runs at run time, so its body is ordinary code without the limits of an `attr` function. It can use package-level names, and the type parameters of a generic type it is written on, but there are no local variables for it to capture. Parameter types and the return type come from the parameter or field it is given to.

  ```baf
  pub attr type Custom<T> struct { pub check fn(T) error }

  pub attr fn custom<T>(check fn(T) error) Custom<T> {
      return Custom<T>{check: check}
  }

  @custom(u => {
      if u.name == u.email { return errors.new("name and email are the same") }
      return nil
  })
  pub type User struct {
      pub name str
      @custom(email => check_email(email))
      pub email str
  }
  ```

- **Objects in attributes:** `&T{...}` in an attribute, or in an `attr` function, makes a variable that lives as long as the program and starts with that value. Each annotation has its own, and so does each instance of a generic type; the fields that get an attribute from the same alias share one. At run time it is an ordinary mutable variable, so an attribute can keep what it computes on first use. Tasks share it, so guard it with `sync.Once` or a lock.

  ```baf
  type Compiled struct {
      once sync.Once
      re   *regexp.Regexp
  }

  pub attr type Pattern struct {
      pub text str
      compiled *Compiled
  }

  pub attr fn pattern(text str) Pattern {
      return Pattern{text: text, compiled: &Compiled{}}
  }
  ```

- **Slices, maps, enum payloads and interface values in attributes:** `@OneOf{values: {"red", "green"}}`, `@Codes{by_name: map[str]i64{"red": 1}}` and `@Rule{limit: .max(3)}` hold constants like any other field. The array of a slice and a map are such objects too: they exist once per annotation, and can be changed at run time.

- Free functions and generic methods take only the attributes of `std/hint`, `@source.track_caller()`, `@simd.target(...)`, which lets a function use the vector operations of `std/simd` that need processor features beyond the baseline, and `@unsafe.no_escape()`, a promise that the function keeps no copy of its reference arguments. Non-generic methods accept these compiler attributes (where applicable) alongside user-defined attributes. The `std/hint` attributes guide code generation without changing behavior: `@hint.cold()` (rarely called; never inlined and placed apart from hot code), `@hint.no_inline()`, and `@hint.preserve_most()` (the function saves almost all registers, so callers keep values in registers across the call; not allowed on methods, generic or `extern` functions). `@hint.cold()` and `@hint.no_inline()` cannot be combined. The `std/hint` attributes apply only to functions. The intrinsics `hint.likely(cond)` and `hint.unlikely(cond)` return `cond` and mark which way a branch usually goes.
- `@source.track_caller()` makes each call to a function pass the call's location as a hidden argument. Inside such a function, `source.caller()` returns that location as a `source.Location` (`file`, `function`, `line`, `column`), and `panic` reports it. Elsewhere, `source.caller()` is an error, including inside closures. `source.here()` returns the location of its own call in any function. A tracked function that calls another tracked function passes on the location it received. A tracked function used as a function value or a bound method value reports where the value was made, and a tracked method called through an interface reports its own declaration. Checks the compiler inserts, such as bounds checks, report their own position. Intrinsic and `extern` functions cannot be tracked.

### 8.2 `comptime` Constructs & Builtins
- **`comptime if cond { ... } else { ... }`:** Evaluates `cond` at compile time and only typechecks/emits the taken branch.
- **`comptime for f := range fields_of<T>() { ... }`:** Unrolls the loop over the fields of struct `T` at compile time. For each field binding `f`:
  - `f.name` (`str`) — field name
  - `f.is_pub` (`bool`) — whether the field is `pub`
  - `f.has_attr<A>()` (`bool`) — whether field `f` carries attribute `A`
  - `f.attr<A>()` (`A`) — attribute value (or zero value if absent)
  - `f.attrs()` — the field's attributes, as the range of another `comptime for`
  - `f.get(v)` — reads the field value from struct value or pointer `v`
  - `f.ptr(v)` — returns a pointer `*FieldType` to the field of addressable `v` or `*T`
- **`comptime for v := range variants_of<T>() { ... }`:** Unrolls the loop over the variants of enum `T` at compile time (also supported inside `switch`). For each variant binding `v`:
  - `v.name` (`str`) — variant name
  - `v.has_payload` (`bool`) — whether the variant carries a payload
  - `v.value` (`T`) — compile-time constant value for a unit variant (error for a payload variant)
- **`comptime for m := range methods_of<T>() { ... }`:** Unrolls the loop over the non-generic methods of struct or enum `T` at compile time, in deterministic declaration order (also supported inside `switch`). Generic methods are skipped. For each method binding `m`:
  - `m.name` (`str`) — method name
  - `m.is_pub` (`bool`) — whether the method is `pub`
  - `m.is_ptr_receiver` (`bool`) — whether the method has a pointer receiver `*T`
  - `m.is_variadic` (`bool`) — whether the method's last parameter is variadic
  - `m.result_count` (`i64`) — number of return values (`0` for `void`, `1` for a single return, `N` for an `N`-tuple)
  - `m.returns_error` (`bool`) — whether the method returns `error` or a tuple ending in `error`
  - `m.has_attr<A>()` (`bool`) — whether method `m` carries attribute `A`
  - `m.attr<A>()` (`A`) — attribute value (or zero value if absent)
  - `m.attrs()` — the method's user-defined attributes (excluding compiler attributes such as `@hint.*` and `@source.track_caller()`), as the range of another `comptime for`
  - `m.Args` — a compiler-synthesized struct type whose public fields have the same names, types, and attributes as `m`'s parameters in order (usable in type positions such as `var args m.Args`, `fields_of<m.Args>()`, and `m.Args{}`)
  - `m.call(recv, args)` — unpacks `args` (of type `m.Args` or `*m.Args`) and invokes `m` on `recv` (of type `T` or `*T`, auto-taking the address or auto-dereferencing like a normal method call), returning `m`'s actual return type(s); respects `pub` visibility
- **`embed.file("path")`** and **`embed.dir("path")`** (package `embed`): The contents of a file (`str`), and a directory as a read-only `fs.FS` (`embed.FS`), as compile-time constants that the executable contains. The path must be a string literal and is relative to the directory of the source file. It uses slashes, and may contain `..`, but neither it nor a symbolic link may lead out of the project. A directory leaves out entries whose names start with `.`; without any files left, or with a link to a directory in it, it is a compile error, as is a path that cannot be read.
- **`comptime for a := range f.attrs() { ... }`**, **`comptime for a := range m.attrs() { ... }`** and **`comptime for a := range attrs_of<T>() { ... }`:** Unroll the loop over the attributes of field `f`, method `m`, or type `T`, in declaration order (also supported inside `switch`). `attrs_of<T>()` is empty for a type without attributes, including builtins. `a` is a compile-time constant of the attribute's own type, so its fields and methods can be used directly or it can be passed to a generic function. It cannot be assigned to or have its address taken. The loop visits every attribute, whichever package declares it, so a library that supports attributes it does not know marks them with one of its own:

  ```baf
  pub attr type Rule struct {}

  fn apply<A, V>(a A, v V) error {
      comptime if has_attr<A, Rule>() {
          return a.check(v)
      }
      return nil
  }

  pub fn validate<T>(v *T) error {
      comptime for f := range fields_of<T>() {
          comptime for a := range f.attrs() {
              try apply(a, f.get(v))
          }
      }
      return nil
  }
  ```
- **Type predicates (compile-time `bool`):**
  `is_bool<T>()`, `is_signed<T>()`, `is_unsigned<T>()`, `is_int<T>()`, `is_float<T>()`, `is_string<T>()`, `is_struct<T>()`, `is_enum<T>()`, `is_array<T>()`, `is_slice<T>()`, `is_map<T>()`, `is_ptr<T>()`, `is_interface<T>()`, `is_same<T, U>()`, `implements<T, I>()`, `has_attr<T, A>()`, `type_attr<T, A>()` (returns `A`).
- **Type extractors (valid in type positions):**
  `elem_of<T>` (element type of pointer `*E` or slice `[]E`), `key_of<T>` (key type of `map[K]V`), and `val_of<T>` (value type of `map[K]V`).

---

## 9. Built-in Functions

| Builtin | Signature / Behavior |
| :--- | :--- |
| `len(x)` | Returns length (`i64`) of `str`, `[N]T`, `[]T`, or `map[K]V`. For `[N]T` it is the constant `N`. |
| `cap(s)` | Returns capacity (`i64`) of slice `[]T`. |
| `new(T)` | Allocates a zero-initialized `T` on the GC heap and returns `*T`. |
| `make(T, ...)` | Allocates `[]T` (`make([]T, len)` or `make([]T, len, cap)`) or `map[K]V` (`make(map[K]V)` or `make(map[K]V, cap)`). |
| `append(s, x, ...)` | Appends one or more elements to slice `s` and returns the resulting slice. `append(s, ...t)` appends every element of slice `t`, or the bytes of a `str` when `s` is a `[]u8`. |
| `grow(s, n)` | Returns slice `s` with room for at least `n` more elements: the same slice when `cap(s) - len(s) >= n`, otherwise a copy whose capacity is exactly `len(s) + n`. Unlike `append`, which doubles, it lets a program choose how fast a slice grows. Panics if `n` is negative. |
| `grow(m, n)` | Makes room in map `m` for `n` more entries, so inserting them does not grow its table (`void`). A table that is too small is replaced at once. Panics if `n` is negative, or if `m` is `nil` and `n > 0`. A function or variable named `grow` hides this builtin. |
| `shrink(m)` | Replaces map `m`'s table with the smallest one that holds its entries, freeing the room that deletions left behind, and returns whether `m` is now that small (`bool`). A small table is replaced at once; an empty map gives up its table. A large table moves its entries a bounded batch at a time: each `shrink` call and each later insertion moves some, so no call pauses in proportion to the map's size. `for !shrink(m) {}` finishes the move now. Returns `true` for a `nil` map or one that is already as small as it can be. A function or variable named `shrink` hides this builtin. |
| `copy(dst, src)` | Copies elements from `src` (`[]T` or `str` when `dst` is `[]u8`) into `dst` and returns element count (`i64`). |
| `delete(m, k)` | Removes key `k` from map `m` (`void`). |
| `panic(v)` | Terminates with a runtime panic (`str`, `error`, numeric, `bool`, or `nil`). Writes `panic: <v>`, the panic's source location and a stack trace to standard error, and runs no deferred calls. Inside `task.contain`, it instead runs the deferred calls of the functions it leaves and `contain` returns a `*task.PanicError`. The checks that the compiler inserts, such as for an index out of range, panic in the same way. See [design/panics.md](design/panics.md) for the errors that always end the process. |
| `unbox<T>(a)` | Unboxes an interface or `any` value to `(T, bool)`; `T` may be an interface. |
| `enum_from<T>(x)` | Converts a runtime integer `x` to integer-backed enum `(T, bool)`, returning `(zero, false)` if `x` does not match any variant. |

---

## 10. Memory Management & Garbage Collection

- Baf uses a **concurrent, non-moving mark-and-sweep garbage collector** that marks on several threads.
- Heap allocations (`new(T)`, slices, maps, boxed interfaces/closures/`any`, and escaped locals) carry exact `BafTypeDesc` pointer-offset metadata computed from the target's data layout, with interior-pointer range tracking for sub-slices and field pointers.
- Stacks and registers have no such metadata. Any word in them that is an address in a heap object keeps that object alive, whatever the type of the word is. A reference that a function no longer uses may or may not keep its object alive, so a program must not rely on when an object is freed.

### 10.1 Raw Memory (`unsafe`)

Importing the standard `unsafe` package gives a program access to memory that the compiler and collector do not check.

- `unsafe.Ptr<T>` holds an address that the collector does not trace. It supports typed `load` and `store`, unaligned access, arithmetic, `cast<U>()`, and conversion to and from `u64`. `T` cannot contain garbage-collected references.
- A `Ptr` into a heap object does not keep that object alive. Heap objects do not move, so the address stays valid while something else keeps the object alive: a normal reference that is used later, or one in a global variable or another live object. A variable that is still in scope but not used again does not count. An address in a local variable happens to keep the object, since the collector scans stacks, but one stored in another object does not.
- `unsafe.size_of<T>()` and `unsafe.align_of<T>()` return the size and alignment of `T` in bytes as `i64`.
- `p.ref()` and `unsafe.ref_from<T>(addr)` turn an address into a `*T`, which gives access to fields. The collector ignores it unless it points at an object of its own.
- `unsafe.func_addr(f)` returns the machine address of a named function, and `unsafe.func_from<F>(code, env)` makes a function value from a code address and the word it receives as its first argument.
- `@unsafe.packed()` on a struct removes padding and reduces the struct's alignment to one byte. A packed struct cannot contain garbage-collected references. The address of a packed field cannot be taken if its type requires a larger alignment.

---

## 11. Task Scheduling

The runtime multiplexes tasks onto worker threads with an M:N scheduler, a Linux epoll netpoller, and a timer heap.

- Tasks share the process heap and file descriptors. The garbage collector coordinates tasks at safepoints and scans the stacks of running and blocked tasks.
- Blocking operations integrated with the scheduler park the task so the worker thread can run other tasks.
- Tasks that access the same memory, with at least one of them writing, must synchronize through `sync`, `task`, or `atomic`. The standard `atomic` package provides atomic integer and `bool` types, `atomic.Pointer<T>`, and functions that operate on an ordinary variable or field with an explicit memory ordering. Orderings must be compile-time values.
- `task.Channel<T>` passes values between tasks, and `task.select` waits for the first of several channel operations and timers. Both are library code without syntax of their own. See [design/channels.md](design/channels.md).
- A panic in any task ends the process, unless `task.contain` contains it. A panic in a child of a scope that was made inside `contain` cancels the scope, waits for its other children, and continues in the task that made the scope.
- Returning from `main` waits for all tasks to drain. The `baf test` runner waits for all tasks started by each test before reporting results.

---

## 12. Packages, Manifest (`baf.toml`) & Dependencies

Baf searches for `baf.toml` from the command's working directory up through its parent directories. The nearest manifest defines the project root. Its required top-level `name` string sets the project's import prefix (e.g. `"myapp"` or `"example.com/myapp"`). Its last path element also names the executable `baf build` produces for the root package (§13.1).

An optional top-level `baf` string sets the minimum compiler version required to load the project or dependency, written as `major.minor.patch` without a leading `v` (e.g. `baf = "0.0.1"`). Baf compares its base `major.minor.patch` against this floor and skips the comparison on `0.0.0` development builds (syntax is still validated).

- Each directory containing `.baf` files is a package. In a project named `myapp`, `import "myapp/config"` loads `config/` next to `baf.toml`, and `import "myapp"` names the root package. A nested `baf.toml` starts a separate project.
- Relative imports are rejected. An import path that matches both a project or dependency package and a bundled package is ambiguous.
- Default import alias is the last path component (e.g., `import "myapp/config"` binds `config`, and `import "example.com/myapp"` binds `myapp`, whatever the directory is called). Explicit aliases (`import tools "myapp/dev-tools"`) resolve conflicts, hyphens, or keyword names.
- Optional `[dependencies]` in `baf.toml` maps repository paths to Git tags, branches, or full commit hashes:

```toml
name = "myapp"

[dependencies]
"example.com/acme/http_tools" = "1.0.0"
```

Baf prepends `https://` to fetch Git dependencies into `.baf/deps/` at the root project. Each dependency must contain `baf.toml` at its root with matching `name`. If a tag and branch share a name, the tag takes precedence; use `refs/heads/...` or `refs/tags/...` to disambiguate.

- `baf.lock`, next to the root project's `baf.toml`, records the commit of every dependency, including indirect ones. Commit it to version control. `baf build`, `run`, `test`, `bench` and `check` write it when it does not match `[dependencies]`, and keep the commits it already has, so a branch or tag that moves changes nothing until `baf get`. With `--locked` they fail instead of writing it. Editors (`baf lsp`, `baf check --overlay`, `baf resolve-import`) never write it. The `baf.lock` of a dependency is ignored.
- A program has one version of each dependency. The root project's `baf.toml` decides if it lists the dependency. Otherwise it is the newest semantic version (a tag such as `1.2.0` or `v1.2.0`) that any of the dependencies asks for, provided they agree on the major version. Different major versions, or revisions that are not versions and name different commits, are an error; list the dependency in the root `baf.toml` to choose one.
- Optional `[replace]` says to use a directory in place of a dependency, to work on both at once:

  ```toml
  [dependencies]
  "example.com/acme/http_tools" = "1.0.0"

  [replace]
  "example.com/acme/http_tools" = "../http_tools"   # relative to baf.toml, or absolute
  ```

  The directory's `baf.toml` must have the same `name`. Its files are used as they are, whatever revision `[dependencies]` asks for, and its own `[dependencies]` count as those of any dependency. Only the root project's table counts, and it also replaces indirect dependencies. An entry needs no counterpart in `[dependencies]`; without one, the name can be any project's, such as `emsql`. A replaced package has no commit in `baf.lock`, which lists its name under `replaced` instead, so removing the entry brings the locked dependency back. `baf get` and `baf tidy` never change `[replace]`.

- Optional `[build]` settings apply to `baf build`. Only the root project's `baf.toml` counts. Dependencies are compiled into the root project's binary, so their `[build]` tables are ignored.

```toml
[build]
strip = true # leave debug info out of the binary (default false)
```

`strip = true` removes the DWARF sections, which gdb and panic stack traces need. Code and run-time behavior do not change: a panic still prints its message and location, followed by `(no stack trace: the program was built without debug info)`. `baf build --strip` and `--no-strip` override the setting for one build. `baf run`, `baf test` and `baf bench` never strip.

- Optional `[link]` settings say how to link the libraries of `extern "name" fn` declarations (§4.1). By default each links as `-lname` from the system's library directories. As with `[build]`, only the root project's table counts.

  ```toml
  [link]
  static = false                  # link the C library and all others statically
  search = ["third_party/lib"]    # directories searched first, relative to baf.toml

  [link.libraries]
  sqlite3 = ["sqlite3", "/opt/x/libfoo.a"]   # linker inputs for "sqlite3": names or paths
  ```

- Optional `[gc]` settings are compiled into the program as the collector's starting values. As with `[build]`, only the root project's table counts.

```toml
[gc]
goal = 100              # heap growth between collections, in percent of the live heap, or "off"
memory_limit = "512MiB" # soft cap on committed heap memory: bytes, a size with KiB..TiB or KB..TB, or "off"
```

A goal of 100 lets the heap reach about twice its live size before a collection finishes. Lower goals use less memory and collect more often. The memory limit lowers the goal as committed heap memory approaches it, and shrinks the caches of freed memory along with it. It stays soft: a live heap above the limit still gets room to allocate. A goal of `"off"` leaves only the limit to start collections. The defaults are a goal of 100 with a 4 MiB minimum heap, and no limit. At run time, the `BAF_GC_GOAL` and `BAF_MEMORY_LIMIT` environment variables override the table in the same forms, and `gc.set_goal` and `gc.set_memory_limit` override both.

---

## 13. Tooling, Build Profiles, Tests & Benchmarks

### 13.1 Build Profiles & CLI
- **`debug`** (`--debug`): Targets a generic CPU (`CodeGenOptLevel::None`, `-O0`). Default for `baf run` and `baf test`.
- **`optimized`** (`--optimized` / `-O`): Targets the host CPU (`OptimizationLevel::O3`, `CodeGenOptLevel::Aggressive`). Default for `baf build` and `baf bench`.
- **Commands:**
  - `baf new <name>`
  - `baf get [--locked]`
  - `baf get -u`
  - `baf get <repository>[@<revision>]...`
  - `baf tidy`
  - `baf build [path] [-o <out>] [--debug | --optimized | -O] [--strip | --no-strip] [--emit-ir] [--report-escapes] [--target web]`
  - `baf run [path] [--debug | --optimized | -O] [-- <args>...]`
  - `baf test [path] [--debug | --optimized | -O] [--no-recursive] [--jobs <n>]`
  - `baf bench [path] [--debug | --optimized | -O] [--no-recursive]`
  - `baf check [path] [--overlay [--hover-info]] [--report-escapes] [--target web]`
  - `baf lsp`
  - `baf resolve-import <import-path>`
  - `baf version`

`baf new <name>` creates a directory named `<name>` in the working directory with `baf.toml` containing the project name, `main.baf` containing a runnable hello-world program, and a `.gitignore` for `.baf/` and the executable. It requires a valid single-component package name and fails if the destination already exists. The names `fmt`, `baf.toml` and `main.baf` are reserved for the starter's import and files.

`baf get` changes `[dependencies]` in `baf.toml`, keeping its comments and format, and `baf.lock` (§12):

- `baf get` fetches all dependencies at their locked commits. `--locked` fails if `baf.lock` does not match `baf.toml`.
- `baf get <repository>@<revision>` adds a dependency or moves it to a tag, branch or commit.
- `baf get <repository>` moves a dependency to its newest version tag, which can have another major version, or to the newest commit if it is at a branch. A new dependency without version tags gets the default branch. Prereleases count only without a release.
- `baf get -u` does that for every dependency in `baf.toml`, except those at a commit hash.

`baf tidy` removes the dependencies that no file of the project imports, counting tests, benchmarks and files for other targets. It keeps those that another dependency needs, since they choose its version. It does not add dependencies.

For `baf build`, `baf run`, and `baf check`, pass a directory to compile the package or a `.baf` file to compile it standalone. Without a path, they use the package in the working directory (`.`).

`baf build -o <out>` writes the executable to `<out>`, a file name or a path relative to the working directory. Without `-o`, `baf build` writes it to the working directory, named:

| Building | Executable name | Example |
| --- | --- | --- |
| The project root package | Last path element of `name` in `baf.toml` | `name = "example.com/you/tool"` → `tool` |
| Any other package directory | The directory's name | `baf build cmd/server` → `server` |
| A single `.baf` file | The file name without `.baf` | `baf build hello.baf` → `hello` |

`.`, `..`, and trailing slashes resolve to the directory they name. If no name results, the executable is `a.out`. `baf.toml` has no setting for the output path; use `-o`.

`baf build --strip` leaves debug info out of the executable, and `--no-strip` keeps it. Without either flag, `baf build` follows `strip` in the `[build]` table of `baf.toml` (§12). With `--target web`, stripping leaves names out of the module, and comments, indentation and support for Node out of the JavaScript that loads it.

`baf build --target web -o dist/app` writes `dist/app.wasm`, a WebAssembly module, and `dist/app.js`, an ES module that loads it from the same directory. Both work in browsers and in Node without other packages:

```js
import { start } from "./app.js";

const app = await start(
	{ notify: (text) => alert(text) }, // the functions of extern "js" fn, if they are not in globalThis
	{ args: [], env: {}, stdout: console.log, stderr: console.error },
);
app.render("hello"); // an extern "js" fn with a body
```

`start` runs `main` and returns the functions that JavaScript can call, which keep working after `main` returns. A program with such functions does not need a `main`: it is then a library, and `start` only prepares it. Each call of `start` is a separate program with its own memory. If the program exits with another status than 0 or panics, `start` or the called function throws a `BafError`, whose `code` is the status. The module needs WebAssembly exceptions with references, SIMD and bulk memory, as in Chrome 137, Firefox 131 and Safari 18.4. The collector is the one of other targets and is part of the module; it runs on the only thread, so programs that start tasks do not compile. Files, sockets and processes compile, but return an error when used.

Programs that can wait for a promise (§4.1) also need JavaScript Promise Integration, `WebAssembly.Suspending`, which Chrome, Firefox and Node have in recent versions; without it, `start` throws an error. In such programs `time.sleep` and `task.sleep` let JavaScript go on while they wait. There is no scheduler, so a call that locks a mutex which a waiting call holds ends the program. The client of `net/http` sends requests with `fetch`, so `http.get` works wherever a program can wait. The rules of browsers apply, such as those for other origins; a URL can be relative to the page; `max_redirects` only says whether to follow redirects; and `dial` and `tls_config` cannot be set.

`baf check --target web` checks a program for this target; `baf run`, `test` and `bench` do not support it.

`baf build --report-escapes` prints source locations and reasons for heap escapes to stderr, including those in imported packages. It reports boxed locals, `new(T)` and `&T{...}` allocations that remain on the heap, closure environments, method receivers, interface boxes, and captured defer arguments. Reports reflect the selected build profile's stack promotion decisions.

`baf check --report-escapes` reports heap escapes as hints without producing an executable. It defaults to the optimized profile and supports unsaved source overlays.

`baf lsp` is a language server for editors. It speaks the Language Server Protocol on standard input and output, and finds the project of each open file from its nearest `baf.toml`.

`baf run` forwards arguments following `--` to the executable. They are available in `os.args()[1:]`, in their original order.

The package loader includes ordinary files alongside files that match the build target. For example, `clock.baf` is shared, `clock.linux.baf` is shared by Linux targets, and `clock.linux_x86_64.baf` is specific to Linux x86-64. Target-specific tests and benchmarks put the target before `.test.baf` or `.bench.baf`, as in `clock.linux_aarch64.test.baf`. An explicitly named file for a different target produces an error.

Recognized OS suffixes are `linux`, `darwin`, and `windows`, each optionally followed by `_x86_64` or `_aarch64`, and `web`, as in `clock.web.baf`. Baf builds native executables on Linux x86-64 and AArch64. The runtime assumes 4 KiB memory pages.

### 13.2 Tests & Benchmarks

`baf test` and `baf bench` search the working directory by default. A directory argument sets the starting directory. Baf runs each package with matching suite files in that directory tree, skipping hidden subdirectories, directory symlinks, and nested projects. An explicit `.baf` file selects that file's suite, and an import path selects its package. The command exits with a nonzero status if any selected package fails to compile or run. `baf test` runs as many packages at a time as there are CPUs, or `--jobs` of them, and prints their output in order.

Pass `--no-recursive` to run the suite in a single package directory without searching its subdirectories.

- `baf test` runs non-generic `test_` functions in `*.test.baf` that return `void`. A test can take a test context or declare no parameters.
- A test that takes a context can end itself with `t.skip(reason)`, and run others within it with `t.run(name, f)`. Those that fail or are skipped are named, as `test/subtest`. The totals count a skipped test as neither passed nor failed, and do not count subtests.
- Tests run with the path of the compiler in the environment variable `BAF` and the build profile, `debug` or `optimized`, in `BAF_PROFILE`.
- `baf bench` runs non-generic `bench_` functions in `*.bench.baf` that take a benchmark context and return `void`. It also supports existing benchmarks in `*.test.baf`. Results report elapsed nanoseconds, bytes allocated, and allocations per operation using cumulative Baf heap accounting.
- By convention, a suite file is named after the file that holds the code it tests or benchmarks and sits beside it in the same package: tests of `parse_float.baf` go in `parse_float.test.baf`, and its benchmarks in `parse_float.bench.baf`.

---

## 14. Future / Planned Features
- Arrays: `[...]T{}` literals, `==`, map keys, and generics over the length
- DWARF debug info emission
