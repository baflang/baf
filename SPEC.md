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
| **Metaprogramming** | User-defined `attr` structs, `@Attr` annotations, `comptime if`, `comptime for` |
| **Concurrency** | Structured task scopes on an M:N scheduler with integrated netpoller & timer heap |
| **Memory management** | Precise shadow-stack mark-and-sweep GC with escape analysis |
| **Linking & runtime** | Freestanding runtime (`no libc`, `no libstdc++`), `_start` entry point, static `ld.lld` |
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

`<`, `<=`, `>` and `>=` apply to two operands of the same numeric type or to two `str` values. Strings order lexicographically by unsigned byte value, and a string orders before any longer string it is a prefix of, matching `strings.compare`.

`&` takes the address of an addressable operand (a variable, field, slice element or element of an addressable array). `&Name{...}` is also allowed: it allocates a new `Name` initialized from the literal and yields `*Name`, the same as `new(Name)` followed by assigning each field. Escape analysis keeps it on the stack when the pointer does not outlive the function.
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
- **Arrays:** `[N]T`. A fixed-length sequence of `N` elements stored inline, with no header or heap allocation of its own. `N` is a non-negative integer constant expression, such as `[4]u8` or `[Rows * Cols]f64`. Arrays are values: they are zero-initialized, and assignment, argument passing and returning copy every element. Literals `[3]i64{1, 2}` list leading elements and zero the rest. Supports indexing `a[i]` (bounds-checked at runtime; a constant out-of-range index is a compile-time error), `len(a)` (a constant), `for i, v := range a` (over a copy taken when the loop starts), `&a[i]`, and slicing `a[low:high]`, which needs an addressable array and shares its storage. Arrays cannot be compared with `==` yet, cannot be map keys, and cannot appear in `extern` signatures. Element types must not hold garbage-collected references (`str`, pointers, slices, maps, interfaces, functions) for now. A local array larger than 16 KiB lives on the heap.
- **Slices:** `[]T`. Dynamic view over a contiguous GC-managed backing array (`[]T{1, 2, 3}`, `make([]T, len)` or `make([]T, len, cap)`). Supports indexing `s[i]`, slicing `s[low:high]`, `s[:high]`, `s[low:]`, `s[:]`, `len(s)`, `cap(s)`, `append(s, x, ...)`, and `copy(dst, src)`.
- **Maps:** `map[K]V`. Hash map keyed by any `comparable` type (`bool`, numeric types, `str`, `*T`). Supports literals `map[str]i64{"a": 1}`, `make(map[K]V)` or `make(map[K]V, cap_hint)`, indexing `m[k]`, comma-ok lookup `v, ok := m[k]`, fallback `m[k] or default_val`, `len(m)`, and `delete(m, k)`.
- **Structs:** `type Name struct { ... }`. Value types. A struct literal names each field it sets, `Name{field: val, other: val}`; omitted fields are zero-initialized and `Name{}` is the zero value. Positional literals such as `Name{v1, v2}` are a compile-time error, so reordering or inserting fields never silently changes what a literal means. (Slice, array and map literals stay positional: `[]i64{1, 2}`.) Fields are stored in declared order, each at its natural alignment, matching the target's C struct layout. `@unsafe.Packed{}` removes the padding.
  - **Context-typed literals:** where the expected type of an expression is a single struct type, the type name may be left out: `{field: val}` or `{}`. The literal means exactly `Name{...}` for that type, with the same field, zero-value, visibility and compile-time-constant rules, so it must name its fields too. The expected type comes from a slice, array or map literal's element, key or value type (`[]Point{{x: 1, y: 2}, {x: 3}}`, `map[str]Point{"a": {x: 1}}`), a struct field (`Line{from: {}, to: {x: 3, y: 4}}`), a call argument (`draw({x: 1, y: 2})`, including `append` and a generic function's parameter once the other arguments have fixed its type), a returned value or tuple slot (`return {x: 1}, nil`), a declared variable or constant type (`var p Point = {x: 1}`), and an assignment target (`p = {x: 1}`, `s.origin = {}`). Anywhere else, including `x := {...}`, an expected type that is `any`, an interface, a pointer or not a struct, or a generic type parameter that only the literal could decide, is a compile-time error: write `Name{...}`. `&{...}` is never inferred: write `&Name{...}`. A `{` that begins a statement opens a block, and in an `if`, `for` or `switch` header `{` opens the body, just as `Name{...}` is not allowed there.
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
- A package-level initializer must be a compile-time value, for both `var` and `const`. Any other initializer is an error, because no code runs before `main` to evaluate it. Assign such values inside a function instead. Compile-time values are:
  - literals, and `nil` for a declared type or struct field that accepts it
  - names of functions
  - constants declared earlier in the package or exported by an imported package
  - struct literals whose fields are compile-time values, except values stored in non-`nil` interface or `any` fields
  - numeric conversions, `unsafe.size_of<T>()`, and `unsafe.align_of<T>()`
  - unary `+`, `-`, and `!`, and binary operators applied to compile-time values. Integer operations wrap as they do at runtime. Division by zero and negative shifts are errors.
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
- `runtime fn` declares a function that is safe to call inside the allocator, collector, and scheduler. It never allocates, emits a write barrier, or pauses for garbage collection, and it can only call other `runtime` functions. The compiler rejects operations that break these rules, including implicit allocations such as escaping variables, closures, and interface conversions. Panics are allowed. On `extern runtime fn`, the modifier is a promise about the external implementation. `runtime` is reserved for the standard library, and it is a keyword only directly before `fn`.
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
  - Type switch: `switch type v := x { case *File: ... case error, Stringer: ... case nil: ... default: ... }` tests the dynamic type of `x`, which must have an interface type or `any`. See [Type switches](#64-type-switches).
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
- Package-level `any` initializers accept [compile-time values](#35-variable--constant-declarations) and `nil`. Boxing a non-pointer value at runtime can allocate.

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
- Functions take only the attributes of `std/hint` and `@source.TrackCaller{}`. The `std/hint` attributes guide code generation without changing behavior: `@hint.Cold{}` (rarely called; never inlined and placed apart from hot code), `@hint.NoInline{}`, and `@hint.PreserveMost{}` (the function saves almost all registers, so callers keep values in registers across the call; not allowed on methods, generic or `extern` functions). `@hint.Cold{}` and `@hint.NoInline{}` cannot be combined. The `std/hint` attributes apply only to functions. The intrinsics `hint.likely(cond)` and `hint.unlikely(cond)` return `cond` and mark which way a branch usually goes.
- `@source.TrackCaller{}` makes each call to a function pass the call's location as a hidden argument. Inside such a function, `source.caller()` returns that location as a `source.Location` (`file`, `function`, `line`, `column`), and `panic` reports it. Elsewhere, `source.caller()` is an error, including inside closures. `source.here()` returns the location of its own call in any function. A tracked function that calls another tracked function passes on the location it received. A tracked function used as a function value or a bound method value reports where the value was made, and a tracked method called through an interface reports its own declaration. Checks the compiler inserts, such as bounds checks, report their own position. Intrinsic and `extern` functions cannot be tracked.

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
| `len(x)` | Returns length (`i64`) of `str`, `[N]T`, `[]T`, or `map[K]V`. For `[N]T` it is the constant `N`. |
| `cap(s)` | Returns capacity (`i64`) of slice `[]T`. |
| `new(T)` | Allocates a zero-initialized `T` on the GC heap and returns `*T`. |
| `make(T, ...)` | Allocates `[]T` (`make([]T, len)` or `make([]T, len, cap)`) or `map[K]V` (`make(map[K]V)` or `make(map[K]V, cap)`). |
| `append(s, x, ...)` | Appends one or more elements to slice `s` and returns the resulting slice. `append(s, ...t)` appends every element of slice `t`, or the bytes of a `str` when `s` is a `[]u8`. |
| `copy(dst, src)` | Copies elements from `src` (`[]T` or `str` when `dst` is `[]u8`) into `dst` and returns element count (`i64`). |
| `delete(m, k)` | Removes key `k` from map `m` (`void`). |
| `panic(v)` | Terminates with a runtime panic (`str`, `error`, numeric, `bool`, or `nil`). Writes `panic: <v>` and the panic's source location to standard error. |
| `unbox<T>(a)` | Unboxes an interface or `any` value to `(T, bool)`; `T` may be an interface. |

---

## 10. Memory Management & Garbage Collection

- Baf uses a **precise shadow-stack mark-and-sweep garbage collector** with parallel collection support across scheduler worker threads.
- Heap allocations (`new(T)`, slices, maps, boxed interfaces/closures/`any`, and escaped locals) carry exact `BafTypeDesc` pointer-offset metadata computed from LLVM's target `DataLayout`, with interior-pointer range tracking for sub-slices and field pointers.
- Functions holding heap pointers maintain a stack-allocated `BafGcFrame` linked into a per-task root stack, making stack scanning 100% precise without conservative scanning.

### 10.1 Raw Memory (`unsafe`)

Importing the standard `unsafe` package gives a program access to memory that the compiler and collector do not check.

- `unsafe.Ptr<T>` holds an address that the collector does not trace. It supports typed `load` and `store`, unaligned access, arithmetic, `cast<U>()`, and conversion to and from `u64`. `T` cannot contain garbage-collected references.
- A `Ptr` into a heap object does not keep that object alive. Heap objects do not move, so the address stays valid while a normal reference to the object remains in scope.
- `unsafe.size_of<T>()` and `unsafe.align_of<T>()` return the size and alignment of `T` in bytes as `i64`.
- `@unsafe.Packed{}` on a struct removes padding and reduces the struct's alignment to one byte. A packed struct cannot contain garbage-collected references. The address of a packed field cannot be taken if its type requires a larger alignment.

---

## 11. Task Scheduling

The runtime multiplexes tasks onto worker threads with an M:N scheduler, a Linux epoll netpoller, and a timer heap.

- Tasks share the process heap and file descriptors. The garbage collector coordinates tasks at safepoints and traces the shadow stacks of running and blocked tasks.
- Blocking operations integrated with the scheduler park the task so the worker thread can run other tasks.
- Tasks that access the same memory, with at least one of them writing, must synchronize through `sync`, `task`, or `atomic`. The standard `atomic` package provides atomic integer and `bool` types, and functions that operate on an ordinary variable or field with an explicit memory ordering. Orderings must be compile-time values.
- Returning from `main` waits for all tasks to drain. The `baf test` runner waits for all tasks started by each test before reporting results.

---

## 12. Packages, Manifest (`baf.toml`) & Dependencies

Baf searches for `baf.toml` from the command's working directory up through its parent directories. The nearest manifest defines the project root. Its required top-level `name` string sets the project's import prefix (e.g. `"myapp"` or `"example.com/myapp"`).

- Each directory containing `.baf` files is a package. In a project named `myapp`, `import "myapp/config"` loads `config/` next to `baf.toml`, and `import "myapp"` names the root package. A nested `baf.toml` starts a separate project.
- Relative imports are rejected. An import path that matches both a project or dependency package and a bundled package is ambiguous.
- Default import alias is the last path component (e.g., `import "myapp/config"` binds `config`). Explicit aliases (`import tools "myapp/dev-tools"`) resolve conflicts, hyphens, or keyword names.
- Optional `[dependencies]` in `baf.toml` maps repository paths to Git tags, branches, or full commit hashes:

```toml
name = "myapp"

[dependencies]
"example.com/acme/http_tools" = "1.0.0"
```

Baf prepends `https://` to fetch Git dependencies on demand into `.baf/deps/` at the root project. Each dependency must contain `baf.toml` at its root with matching `name`. If a tag and branch share a name, the tag takes precedence; use `refs/heads/...` or `refs/tags/...` to disambiguate.

- Optional `[build]` settings apply to `baf build`. Only the root project's `baf.toml` counts. Dependencies are compiled into the root project's binary, so their `[build]` tables are ignored.

```toml
[build]
strip = true # leave debug info out of the binary (default false)
```

`strip = true` removes the DWARF sections, which gdb and panic stack traces need. Code and run-time behavior do not change: a panic still prints its message and location, followed by `(no stack trace: the program was built without debug info)`. `baf build --strip` and `--no-strip` override the setting for one build. `baf run`, `baf test` and `baf bench` never strip.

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
  - `baf build <path> [-o <out>] [--debug | --optimized | -O] [--strip | --no-strip] [--emit-ir] [--report-escapes]`
  - `baf run <path> [--debug | --optimized | -O] [-- <args>...]`
  - `baf test [path] [--debug | --optimized | -O] [--no-recursive]`
  - `baf bench [path] [--debug | --optimized | -O] [--no-recursive]`
  - `baf check <path> [--overlay [--hover-info]] [--report-escapes]`
  - `baf resolve-import <import-path>`
  - `baf version`

For `baf build`, `baf run`, and `baf check`, pass a directory to compile the package or a `.baf` file to compile it standalone.

`baf build --strip` leaves debug info out of the executable, and `--no-strip` keeps it. Without either flag, `baf build` follows `strip` in the `[build]` table of `baf.toml` (§12).

`baf build --report-escapes` prints source locations and reasons for heap escapes to stderr, including those in imported packages. It reports boxed locals, `new(T)` and `&T{...}` allocations that remain on the heap, closure environments, method receivers, interface boxes, and captured defer arguments. Reports reflect the selected build profile's stack promotion decisions.

`baf check --report-escapes` reports heap escapes as hints without producing an executable. It defaults to the optimized profile and supports unsaved source overlays.

`baf run` forwards arguments following `--` to the executable. They are available in `os.args()[1:]`, in their original order.

The package loader includes ordinary files alongside files that match the build target. For example, `clock.baf` is shared, `clock.linux.baf` is shared by Linux targets, and `clock.linux_x86_64.baf` is specific to Linux x86-64. Target-specific tests and benchmarks put the target before `.test.baf` or `.bench.baf`, as in `clock.linux_aarch64.test.baf`. An explicitly named file for a different target produces an error.

Recognized OS suffixes are `linux`, `darwin`, and `windows`, each optionally followed by `_x86_64` or `_aarch64`. Baf builds native executables on Linux x86-64 and AArch64. The runtime assumes 4 KiB memory pages.

### 13.2 Tests & Benchmarks

`baf test` and `baf bench` search the working directory by default. A directory argument sets the starting directory. Baf runs each package with matching suite files in that directory tree, skipping hidden subdirectories, directory symlinks, and nested projects. An explicit `.baf` file selects that file's suite, and an import path selects its package. The command exits with a nonzero status if any selected package fails to compile or run.

Pass `--no-recursive` to run the suite in a single package directory without searching its subdirectories.

- `baf test` runs non-generic `test_` functions in `*.test.baf` that return `void`. A test can take a test context or declare no parameters.
- `baf bench` runs non-generic `bench_` functions in `*.bench.baf` that take a benchmark context and return `void`. It also supports existing benchmarks in `*.test.baf`. Results report elapsed nanoseconds, bytes allocated, and allocations per operation using cumulative Baf heap accounting.
- By convention, a suite file is named after the file that holds the code it tests or benchmarks and sits beside it in the same package: tests of `parse_float.baf` go in `parse_float.test.baf`, and its benchmarks in `parse_float.bench.baf`.

---

## 14. Future / Planned Features
- Arrays: `[...]T{}` literals, `==`, map keys, generics over the length, and elements holding garbage-collected references
- Typed channels and `select` on the task scheduler
- DWARF debug info emission in LLVM codegen
