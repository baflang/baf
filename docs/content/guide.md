+++
title = "Language Guide"
description = "Learn Baf syntax, types, generics, implicit interfaces, error handling, comptime attributes, and structured concurrency."

[[sidebar]]
title = "Language Guide"
links = [
  { url = "#getting-started", title = "Getting Started & CLI" },
  { url = "#packages", title = "Packages & baf.toml" },
  { url = "#types", title = "Types & Declarations" },
  { url = "#control-flow", title = "Control Flow & switch" },
  { url = "#functions", title = "Functions, Methods & Closures" },
  { url = "#generics", title = "Generics & Interfaces" },
  { url = "#errors", title = "Error Handling: try, catch, or" },
  { url = "#dynamic-any", title = "Dynamic any & unbox" },
  { url = "#comptime", title = "Attributes & comptime" },
  { url = "#concurrency", title = "Structured Concurrency" },
  { url = "#embed", title = "Embedded Files" },
  { url = "#images", title = "Images" },
  { url = "#mail", title = "Mail" },
  { url = "#gc", title = "Memory & GC" },
  { url = "#testing", title = "Testing & Benchmarks" },
]

[[sidebar]]
title = "Resources"
links = [
  { url = "/stdlib/", title = "Standard Library" },
  { url = "/autocert/", title = "Automatic HTTPS" },
  { url = "/spec/", title = "Specification" },
]
+++

# Baf Language Guide

<p class="lead">
A practical tour of Baf's syntax, type system, compile-time metaprogramming, structured concurrency, and tooling.
</p>

## Getting Started & CLI {#getting-started}

[Install the prebuilt Baf release](/#quick-start) for Linux x86-64 or ARM64.
Run `baf version` to verify the installation.

### Hello, Baf {#hello-world}

Create a project and enter its directory.

``` title="New project"
baf new hello
cd hello
```

Baf creates the following two files. Baf requires `baf.toml` even for single-file programs.

``` title="baf.toml"
name = "hello"
```

```baf title="main.baf"
import "fmt"

fn main() void {
	fmt.println("Hello, world!")
}
```

From the project directory, run the program. It prints `Hello, world!`.

``` title="Run"
baf run
```

You can also typecheck the source and build a standalone executable.

``` title="Check & Build"
baf check
baf build
./hello
```

### CLI commands {#cli}

Every Baf executable starts in the root package's `fn main() void` or `fn main() error`.
Returning `nil` from `fn main() error` exits with status `0`. Returning a
non-`nil` error prints `err.error()` to stderr and exits with status `1`.

<div class="table-wrap">

| Command | Default Profile | Description |
| --- | --- | --- |
| `baf new <name>` | — | Create a project directory with `baf.toml`, `main.baf` and `.gitignore`; fails if the directory already exists |
| `baf get [<repository>[@<revision>]...]` | — | Fetch the dependencies, or add or upgrade the ones named; `-u` upgrades all in `baf.toml` |
| `baf tidy` | — | Remove the dependencies that nothing needs |
| `baf run [path] [-- <args>...]` | `--debug` | Compile to a temporary static binary and run it, forwarding arguments after `--` |
| `baf build [path] [-o <out>]` | `--optimized` | Compile static ELF executable (generic CPU by default; supports `--cpu`, `--emit-ir`, and `--report-escapes`), or WebAssembly with [`--target web`](#web) |
| `baf test [path]` | `--debug` | Run `test_` functions in `*.test.baf` files |
| `baf bench [path]` | `--optimized` | Run `bench_` functions (host CPU by default) and report ns/op and allocs |
| `baf check [path]` | — | Typecheck source (supports `--overlay` for editors) |
| `baf lsp` | — | Run the language server for editors (diagnostics, formatting, hover, completion, signature help, navigation, references, rename, symbols, semantic tokens, and import code actions) |
| `baf version` | — | Print the installed compiler version |

</div>

Without a path, `baf run`, `baf build` and `baf check` use the package in the
current directory. Without `-o`, `baf build` names the executable after the last element of
`name` in `baf.toml` when it builds the project root (`github.com/you/tool` gives
`tool`), after the directory for any other package (`cmd/server` gives `server`),
and after the file for a single `.baf` file.

`baf build --report-escapes` prints heap escapes with source locations and reasons to stderr, including imported packages. Reports reflect the selected build profile's stack promotion decisions.

### WebAssembly {#web}

`baf build --target web` compiles a program for browsers and Node. `extern "js" fn` declares a JavaScript
function that the program calls or, with a body, defines one that JavaScript calls.

```baf title="app.baf"
import "fmt"

extern "js" fn notify(text str) void

extern "js" fn greet(name str) str {
	notify("greeting " + name)
	return "Hello, " + name + "!"
}

fn main() void {
	fmt.println("ready")
}
```

``` title="Build"
mkdir -p dist
baf build --target web app.baf -o dist/app
```

This writes `dist/app.wasm` and `dist/app.js`, which loads it:

```js title="page.js"
import { start } from "./app.js";

const app = await start({ notify: (text) => console.log(text) });
document.title = app.greet("Ada");
```

`app.js` only has the code that the program needs. For a page in production, add `--strip`, which leaves
names for debugging out of `app.wasm`, and comments, indentation and support for Node out of `app.js`.

These functions take and return numbers, `bool`, `str`, `[]u8` and `*js.Value`.
Baf can also pass functions to JavaScript, as shown below.

A `*js.Value` is any JavaScript value, such as an element of the page. With `=`, the code of a
JavaScript function is part of the program. It is an expression that can use the parameters and
everything global:

```baf title="app.baf"
import "js"

extern "js" fn create(tag str) *js.Value = "document.createElement(tag)"
extern "js" fn set_text(element *js.Value, text str) void = "element.textContent = text"
extern "js" fn append_to(parent *js.Value, child *js.Value) void = "parent.append(child)"
extern "js" fn find(id str) *js.Value = "document.getElementById(id)"

fn main() void {
	list := find("list")
	if list == nil {
		return
	}
	for _, name := range []str{"Ada", "Grace"} {
		item := create("li")
		set_text(item, name)
		append_to(list, item)
	}
}
```

This is the fastest way to use JavaScript. For code that runs rarely, the package `js` can also find
things by name, without declarations:

```baf
js.global("document").get("body").set("className", js.string("dark"))
```

JavaScript can free a value once the program does not refer to it any more.

A JavaScript function can take a Baf function, for example to listen to events:

```baf title="app.baf"
import (
	"fmt"
	"js"
)

extern "js" fn find(id str) *js.Value = "document.getElementById(id)"
extern "js" fn set_text(element *js.Value, text str) void = "element.textContent = text"
extern "js" fn on(element *js.Value, event str, handler fn(*js.Value) void) void = "element.addEventListener(event, handler)"

fn main() void {
	button := find("button")
	clicks := 0
	on(button, "click", event => {
		clicks++
		set_text(button, fmt.sprintf("%d clicks", clicks))
	})
}
```

A handler that waits, for example for `http.get`, needs `async` before its type: `handler async fn(*js.Value) void`.

A listener that refers to its own element, like this one, keeps both in memory until you remove the
listener, even if the element is not on the page any more. That does not matter for a few elements that
stay. If a page keeps replacing elements, get the element from the event (`event.currentTarget`), or
listen on a parent that stays.

With `async`, a function can wait. `http.get` uses `fetch` there, and JavaScript goes on
until the promise that it gets has a value:

```baf title="app.baf"
import "net/http"

extern "js" async fn load(url str) str {
	response := http.get(url) catch err {
		return err.error()
	}
	data := response.read_all(1 << 20) catch err {
		return err.error()
	}
	return str(data)
}
```

```js title="page.js"
const text = await app.load("/data.json");
```

Without a body, `extern "js" async fn` declares a JavaScript function that returns a promise, and
Baf waits for its value. This needs a recent version of Chrome, Firefox or Node.

`main` runs once, in `start`, and the functions keep working after it returns. A library that has
nothing to do at the start can leave `main` out.

Programs for the web cannot start tasks yet, and opening files and sockets returns an error.

## Packages, Visibility & `baf.toml` {#packages}

Baf searches upward from the working directory for `baf.toml`. An optional top-level `baf = "0.0.1"`
sets the minimum compiler version (skipped on `0.0.0` builds). Each directory of `.baf` files
is a package. Every top-level declaration and struct field is **package-private** unless prefixed with `pub`.
Imports bind to their last path segment by default, or use an explicit alias when avoiding collisions or non-identifier names such as hyphens.

``` title="baf.toml"
name = "myapp"

[dependencies]
"example.com/acme/http-tools" = "1.0.0"
```

`baf get example.com/acme/http-tools` adds a dependency at its newest version, or upgrades it.
Baf records the exact commits in `baf.lock`. Commit that file, so that every build uses the
same code even if a branch or tag moves. In CI, `baf build --locked` fails if it is out of date.

To work on a dependency along with your program, use your copy of it in place of the published one:

``` title="baf.toml"
[replace]
"example.com/acme/http-tools" = "../http-tools"
```

The path is relative to `baf.toml`. Only the `[replace]` of the program that you build counts, so a dependency cannot
bring its own. A project that is not published anywhere works too, under the `name` in its `baf.toml`.

```baf title="imports & visibility"
import (
    "fmt"
    "myapp/config"
    tools "example.com/acme/http-tools"
)

pub type User struct {
    pub id i64
    secret str
}
```

## Types & Declarations {#types}

Baf uses `PascalCase` for user-defined types and `snake_case` for variables, functions, fields, and packages.
Semicolons are inserted automatically at newlines after expressions, identifiers, literals, and closing delimiters.

- **Scalars:** `bool`, `i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`, `f32`, `f64`, `str`, `any`, `error`, and `void` (return type only).
- **Composites:** pointers `*T`, slices `[]T`, maps `map[K]V` (where `K` is `comparable`), structs (which compare with `==` and work as map keys when all of their fields do), interfaces, and function types `fn(A) B`.
- **Defaults:** integer literals default to `i64`, byte/char literals (`'a'`, `'\x08'`) to `u8`, and floats to `f64` unless a surrounding type annotation, operand, parameter, or return type provides context.
- **Strings:** `"tab\t"` takes the escapes `\n \r \t \\ \" \0` and `\xHH`. A raw string in backquotes, such as `` `\d+\.\d+` ``, has no escapes and can span lines.
- **Struct literals:** `Point{x: 1, y: 2}` names every field it sets; the rest are zero, and positional `Point{1, 2}` is rejected so reordering fields can't change a literal's meaning. Where the context already expects one struct type (a slice or map element, a field, a parameter, a return value, a typed variable), the name can go: `[]Point{{x: 1, y: 2}, {x: 3}}`, `draw({x: 1, y: 2})`, `return {}, nil`. `p := {x: 1}` has no type to take, so write `Point{x: 1}`. Slices work the same way: `greet({"Bob", "Sam"})` passes a `[]str`, but `names := {"Bob", "Sam"}` needs `[]str{"Bob", "Sam"}`. So do arrays, as in `[][2]str{{"a", "b"}}`. Map literals always write their type.

```baf title="declarations.baf"
const max_items i64 = 64

fn demo() void {
    count := 10              // i64
    var mask u64 = 0xff      // u64
    next := mask + 1         // u64 (inferred from operand)

    nums := []i64{1, 2, 3}
    nums = append(nums, 4)
    sub := nums[1:3]         // []i64{2, 3}

    scores := map[str]i64{"alice": 10}
    val, ok := scores["bob"]
    _ = val
    _ = ok
}
```

A package-level `var` can start with the result of a function call. The call runs during the build, so nothing runs
before `main`, and a panic in it is a compile-time error:

```baf title="initializers.baf"
import (
    "fmt"
    "math/rand"
    "regexp"
)

var random = rand.seeded(42)
var limits = map[str]i64{"free": 10, "pro": 1000}
var word = regexp.compile("^[a-z]+$") catch err { panic(err.error()) }

fn main() void {
    fmt.printf("%d %d %v\n", random.int_range(1, 7), limits["pro"], word.matches("hello"))
}
```

Such code cannot do I/O, read the clock, start tasks or use other package-level variables. The initializer of a `const`
must be a constant expression.

## Control Flow & `switch` {#control-flow}

Conditions in `if`, `for`, and `switch` do not use parentheses.
`switch` cases never fall through implicitly, and `comptime if` / `comptime for` can generate cases at compile time.

```baf title="control_flow.baf"
for i := 0; i < 5; i++ {
    // C-style loop
}

for idx, item := range []str{"a", "b"} {
    fmt.printf("%d:%s\n", idx, item)
}

switch n := compute(); {
case n < 0:
    return "negative"
case n == 0, n == 1:
    return "small"
default:
    return "other"
}
```

Use `defer call(...)` to schedule cleanup in LIFO order when the enclosing function returns.

## Functions, Methods & Closures {#functions}

Every function declares an explicit return type (including `void` or multiple-return tuples `(T1, T2)`).
Arrow closures infer parameter and return types from context when available, and capture mutated variables by reference.
Each round of a loop has its own loop variables, so a closure or task started in one round keeps that round's values.

```baf title="functions_closures.baf"
type Counter struct {
    n i64
}

pub fn (c *Counter) inc(delta i64) i64 {
    c.n += delta
    return c.n
}

fn make_adder(base i64) fn(i64) i64 {
    total := base
    return delta => {
        total += delta
        return total
    }
}

fn main() void {
    c := Counter{n: 5}
    bump := c.inc // bound method value
    _ = bump(3)   // c.n == 8

    add := make_adder(10)
    _ = add(5)    // 15
}
```

## Generics & Implicit Interfaces {#generics}

Generics use `<T>` on functions, structs, methods, and interfaces, and are monomorphized at compile time.
Constraints may be omitted, `any`, any interface type, or built in: `comparable` (works with `==`),
`ordered` (works with `<`: numbers and `str`), `number`, `integer` and `float`.

```baf
fn largest<T ordered>(items []T, fallback T) T {
    best := fallback
    for _, item := range items {
        if item > best { best = item }
    }
    return best
}
```

<div class="callout">
<strong>Method Generics &amp; Interface Satisfaction</strong>
Non-generic methods (including non-generic methods on an instantiated generic struct like <code>Box&lt;i64&gt;</code>)
satisfy interfaces implicitly. Generic methods like <code>transform&lt;U&gt;</code> use static dispatch only and do not participate in interface satisfaction.
</div>

```baf title="generics_interfaces.baf"
type Mapper<T> interface {
    map_val(x T) T
}

type Box<T> struct {
    value T
}

fn (b *Box<T>) transform<U>(f fn(T) U) Box<U> {
    return Box<U>{value: f(b.value)}
}

fn map_slice<T, U>(items []T, f fn(T) U) []U {
    out := make([]U, 0, len(items))
    for _, it := range items {
        out = append(out, f(it))
    }
    return out
}
```

## Error Handling: `try`, `catch`, and `or` {#errors}

Baf avoids hidden exceptions. Functions return `error` or `(T, error)`, and callers choose
between propagation (`try`), inline recovery (`catch`), or non-error fallbacks (`or`).

```baf title="error_handling.baf"
fn sum_parsed(a str, b str) (i64, error) {
    // try returns early if parse_i64 fails
    x := try strconv.atoi(a)
    y := try strconv.atoi(b)
    return x + y, nil
}

fn handle_inline() void {
    val := strconv.atoi("42") catch err {
        fmt.printf("bad int: %s\n", err.error())
        return
    }
    _ = val

    // With a value, 'catch' drops the error and uses the value instead
    retries := strconv.atoi("many") catch 3
    _ = retries

    // 'or' handles maps, pointers, bools, and (T, bool) tuples
    cfg := map[str]i64{"port": 8080}
    port := cfg["port"] or 3000
    _ = port
}
```

Streams such as files and network responses can fail between any two items. Their iterators return an
`error`, and `try for` propagates it, including an error from cleaning up after
`break` or `return`. Calls in the body still need their own `try`.

```baf title="try_for.baf"
fn sum_first_column(input io.Reader) (i64, error) {
    total := 0
    try for record := range csv.new_reader(input).records() {
        total += try strconv.atoi(record[0])
    }
    return total, nil
}
```

## Dynamic Values: `any` & `unbox<T>` {#dynamic-any}

`any` holds any storable Baf value together with its exact runtime type identity.
Use `unbox<T>(v)` to extract `(T, bool)` safely, or `switch type` to branch on the dynamic type.
Both work on any interface value too, and an interface type matches every type that implements it.

```baf title="any_unbox.baf"
payload := map[str]any{"msg": "ok", "code": 200}
if code, ok := unbox<i64>(payload["code"]); ok {
    fmt.printf("status=%d\n", code)
}

switch type v := payload["msg"] {
case str:
    fmt.println(v)          // v is str
case error:
    fmt.println(v.error())  // v is error
case nil:
    fmt.println("missing")
}
```

## Attributes & `comptime` {#comptime}

Define metadata structs with `attr type` and functions that make them with `attr fn`, attach them to structs,
enums or fields with `@name(...)`, and inspect them at compile time using `comptime if` and
`comptime for f := range fields_of<T>()`. A struct literal, `@Attr{...}`, works too where the type is visible.
This powers zero-reflection-overhead serialization in `encoding/json`.

```baf title="comptime_attrs.baf"
import "encoding/json"

attr type Range struct {
    min i64
    max i64
}

pub attr fn between(min i64, max i64) Range {
    return Range{min: min, max: max}
}

pub type Account struct {
    @between(1, 9999)
    @json.rename("account_id")
    pub id i64

    @json.omit_empty()
    pub nick str
}

fn validate_ranges<T>(v *T) error {
    comptime for f := range fields_of<T>() {
        comptime if f.has_attr<Range>() {
            const r = f.attr<Range>()
            val := f.get(v)
            if val < r.min || val > r.max {
                return errors.new("out of range: " + f.name)
            }
        }
    }
    return nil
}
```

A library can also discover attributes that its users declare. `f.attrs()` lists the attributes of a field and
`attrs_of<T>()` those of a type. Each has its own type, so a marker attribute tells the library which ones to use:

```baf title="rules.baf"
import "errors"

pub attr type Rule struct {}

@Rule{}
pub attr type MaxLen struct { pub n i64 }

pub fn (r MaxLen) check(v str) error {
    if i64(len(v)) > r.n {
        return errors.new("too long")
    }
    return nil
}

// A field declared as Username carries the attributes of the alias.
@MaxLen{n: 20}
pub type Username = str

pub type User struct {
    pub name Username
}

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

An `attr fn` makes an attribute at compile time, so a library can offer a shorter way to write one and reject
uses that make no sense. Its type parameter is the type of the annotated field, and `panic` reports a compile-time
error at the annotation:

```baf title="valid.baf"
pub attr type Text struct {
    pub min i64
    pub max i64
    pub req bool
}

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

    // @text(.req) here is an error: '@text' on type 'i64': only works on str
    pub age i64
}
```

An attribute can also hold a function. The lambda below is stored at compile time and runs when `validate` calls it,
so it is ordinary code that can use maps, `append` and any package.

An `attr fn` can call ordinary functions, which then run during the build. Here `regexp` compiles the pattern, and the
program contains the compiled result, so nothing is left to do at run time. A bad pattern such as `@regexp("[a-z")`
does not build: `'@regexp': regexp: unclosed character class at byte 4`. Code that does I/O, starts tasks or uses
package-level variables cannot run there, and the result cannot hold a closure that the function made:

```baf title="checks.baf"
import (
    "errors"
    re "regexp"
    "strings"
)

pub attr type Custom<T> struct {
    pub check fn(T) error
}

pub attr fn custom<T>(check fn(T) error) Custom<T> {
    return Custom<T>{check: check}
}

pub attr type Regexp struct {
    pub pattern str
    compiled    *re.Regexp
}

pub attr fn regexp(pattern str) Regexp {
    compiled := re.compile(pattern) catch err { panic(err.error()) }
    return Regexp{pattern: pattern, compiled: compiled}
}

pub fn (r Regexp) check(s str) error {
    if !r.compiled.matches(s) {
        return errors.new("must match " + r.pattern)
    }
    return nil
}

pub fn validate<T>(v *T) error {
    comptime for f := range fields_of<T>() {
        comptime for a := range f.attrs() {
            try a.check(f.get(v))
        }
    }
    comptime for a := range attrs_of<T>() {
        try a.check(*v)
    }
    return nil
}

@custom(u => {
    if u.name == u.email { return errors.new("name and email are the same") }
    return nil
})
pub type User struct {
    @regexp("^[a-z]+$")
    pub name str

    @custom(email => {
        if !strings.contains(email, "@") { return errors.new("not an email address") }
        return nil
    })
    pub email str
}
```

## Structured Concurrency (`task`) {#concurrency}

Tasks run on Baf's M:N scheduler inside lexical scopes. A scope never exits until all child tasks spawned
with `s.spawn` have settled, and cancellation propagates down the scope tree to sleeping tasks and netpoll I/O.
`with_timeout` returns `task.err_deadline_exceeded()` if the deadline cut something short. Work that is done in spite of it
returns `nil`, so an error means that something may be missing.

```baf title="tasks.baf"
import (
    "task"
    "time"
)

fn fetch_all() error {
    return task.with_timeout(time.seconds(5), (s task.Scope) error => {
        s.spawn(() error => {
            try task.sleep(time.milliseconds(50))
            return nil
        })
        s.spawn(() error => {
            return nil
        })
        return nil
    })
}
```

### Channels {#channels}

A `task.Channel<T>` passes values between tasks. `send` waits while the channel is full and `recv` while it
is empty, and both return an error when the scope is cancelled. `try for` receives until the channel is closed:

```baf title="channel.baf"
import (
    "fmt"
    "task"
)

type Event enum { tick, line(str), resize(i64) }

fn main() error {
    events := task.channel<Event>(16) // holds up to 16 values
    return task.scope(s => {
        s.spawn(() error => {
            defer events.close()
            try events.send(.line("hello"))
            return events.send(.resize(80))
        })
        try for event := range events.items() {
            switch event {
            case .tick: fmt.println("tick")
            case .line(text): fmt.println(text)
            case .resize(width): fmt.printf("%d columns\n", width)
            }
        }
        return nil
    })
}
```

To wait on several channels, `task.select_each` turns their values into one type, here for a `lines`
channel of `str` and a `sizes` channel of `i64`:

```baf
try for event := range task.select_each<Event>(
    lines.on_recv(text => Event.line(text)),
    sizes.on_recv(width => Event.resize(width)),
    task.after(time.seconds(1), Event.tick), // after a second without a value
) {
    ...
}
```

`task.select` waits only once, and can also send with `on_send`. A task that stops receiving early should
close the channel or cancel the scope, since tasks that send would otherwise wait forever.

### Containing panics {#panics}

A panic means that the program has a bug, and it ends the process. Return an `error` for failures that
callers should expect. Where unrelated work meets, such as the jobs of a queue, `task.contain` keeps a bug in
one job from ending the others:

```baf title="contain.baf"
fn run_job(job fn() error) void {
    err := task.contain(job)
    if p, ok := unbox<*task.PanicError>(err); ok {
        fmt.printf("job failed: %s\n%s", p.error(), p.trace)
    }
}
```

Deferred calls run while a contained panic leaves their functions, so unlock with `defer m.unlock()`. A panic in
a child task cancels its scope and continues in the task that made the scope. Running out of memory or
stack, misuse of a `sync` type, and missing randomness end the process even inside `contain`.
`http.Server` contains the panics of handlers: it closes the connection and calls `on_panic`, which by default
prints the panic and its trace.

## Strings, Slices & Iterators {#collections}

`strings` and `bytes` have the same functions for searching, trimming, splitting and replacing.
`slices` sorts, searches and edits slices of any type:

```baf title="collections.baf"
import (
    "cmp"
    "fmt"
    "iter"
    "slices"
    "strings"
)

type User struct { name str; age i64 }

fn main() void {
    words := strings.fields(strings.replace("the cat, the dog", ",", ""))
    slices.sort(words)
    words = slices.compact(words)               // cat, dog, the
    at, found := slices.binary_search(words, "dog")
    fmt.printf("%d %t\n", at, found)            // 1 true
    fmt.printf("%d\n", slices.max([]i64{3, 9, 4}) or 0)

    users := []User{{name: "Ann", age: 30}, {name: "Bob", age: 25}}
    slices.sort_func(users, (a, b) => cmp.compare(a.age, b.age))

    log := "ok\nerror: disk\n\nerror: net\n"
    errors := iter.filter(strings.lines(log), line => strings.has_prefix(line, "error: "))
    for i, line := range iter.enumerate(iter.take(errors, 10)) {
        fmt.printf("%d %s\n", i, line)
    }
}
```

- `slices.sort` takes any `ordered` type. `sort_func` takes a comparison, which `cmp.compare` helps to write, and `sort_stable_func` keeps equal elements in their order.
- `insert`, `delete` and `compact` work in place and return the new slice, as `append` does.
- An iterator is a function, so `iter.map`, `filter`, `take`, `skip`, `chain` and `zip` do nothing until a loop, or a function like `iter.collect`, runs through them. They stop as soon as the loop does. `slices.values` makes an iterator from a slice.

## Dates, Times & Time Zones {#time}

A `time.Time` is an instant. A `time.Date` is a day of the calendar, and a `time.DateTime` is what the calendar and
the clocks in a time zone show at an instant. `time/tz` loads zones from the time zone database of the system:

```baf title="dates.baf"
import (
    "fmt"
    "time"
    "time/tz"
)

fn main() error {
    paris := try tz.load("Europe/Paris")
    start := time.Date{year: 2026, month: 3, day: 28}.at(9, 0, 0, paris)
    next := start.add_days(1)
    fmt.println(next.format("%A, %B %-d, %R %Z"))         // Sunday, March 29, 09:00 CEST
    fmt.println(next.time().sub(start.time()).string())   // 23h0m0s: the clocks changed

    due := try time.parse_in("%F %R", "2026-12-23 17:30", paris)
    fmt.println(due.time().string())                      // 2026-12-23T16:30:00Z
    fmt.println(time.now().in_zone(tz.local()).string())

    timeout := try time.parse_duration("1h30m")
    fmt.printf("%d minutes\n", timeout.milliseconds() / 60000) // 90 minutes
    return nil
}
```

Layouts use the directives of `strftime`; [`DateTime.format`](../stdlib/#time) lists them. A minimal container image
may lack the database: install its `tzdata` package.

## Compression & Archives {#archives}

`compress/zstd` has the best trade between speed and size. `compress/gzip`, `compress/zlib` and `compress/flate` are for
what needs these formats. All of them work on streams, so an archive can be written or read without holding it in memory:

```baf title="archives.baf"
import (
    "archive/tar"
    "archive/zip"
    "bufio"
    "compress/zstd"
    "fmt"
    "io"
    "io/fs"
    "os"
)

fn backup(dir str, path str) error {
    file := try os.create(path)
    defer file.close()
    packed := zstd.new_writer(file)
    archive := tar.new_writer(packed)
    try archive.add_fs(fs.dir_fs(dir))
    try archive.close()
    return packed.close()
}

fn list(path str) error {
    file := try os.open(path)
    defer file.close()
    archive := tar.new_reader(zstd.new_reader(bufio.new_reader(file)))
    for {
        entry, err := archive.next()
        if err == io.eof() {
            return nil
        }
        try err
        fmt.printf("%s has %d bytes\n", entry.name, entry.size)
    }
    return nil
}

fn main() error {
    try backup("docs", "docs.tar.zst")
    try list("docs.tar.zst")

    // A ZIP archive has an index, and can be used like a directory.
    site := try zip.open("site.zip")
    defer site.close()
    fmt.println(str(try fs.read_file(site, "index.html")))
    return nil
}
```

Names in an archive can be anything, such as `../../.bashrc`. Before writing an entry to a path from an archive that
somebody else made, check it with `filepath.is_local`.

## Embedded Files {#embed}

`embed.file` and `embed.dir` put files into the executable when it is built, so that it runs without them:

```baf title="embed.baf"
import (
    "embed"
    "net/http"
)

const version str = embed.file("VERSION")

fn main() error {
    mux := http.new_serve_mux()
    try mux.handle("GET /", http.file_server(embed.dir("public")))
    try mux.handle_func("GET /version", (w, r) => {
        _, _ = w.write([]u8(version))
    })
    return http.listen_and_serve(":8080", mux)
}
```

Paths are string literals, relative to the source file, and cannot leave the project. A directory is an `fs.FS`; files in
it whose names start with a dot are left out. `[]u8(embed.file("logo.png"))` copies a file into bytes.

## Images {#images}

`image/png` and `image/jpeg` decode and encode pictures, and `image` has what thumbnails need:

```baf title="thumbnail.baf"
import (
    "errors"
    "image"
    "image/jpeg"
    "image/png"
)

fn thumbnail(upload []u8) ([]u8, error) {
    var picture *image.Image
    switch image.sniff(upload) {
    case "image/png":
        picture = try png.decode(upload)
    case "image/jpeg":
        picture = try jpeg.decode(upload)
    default:
        return nil, errors.new("unsupported picture")
    }
    return jpeg.encode(picture.cover(100, 100), jpeg.default_quality)
}
```

`cover` fills the size and cuts off what sticks out, `fit` keeps all of the picture, and `resize` takes any size.
`jpeg.decode` turns photos upright. The decoders refuse pictures of more than 67 million pixels, which take 256 MiB each;
`decode_limited` sets another limit.

## Mail {#mail}

`net/smtp` hands mail to a server that delivers it, such as that of a mail provider:

```baf title="mail.baf"
import (
    "net/smtp"
    "os"
)

fn main() error {
    return smtp.send(smtp.Config{
        address: "smtp.example.com:587",
        username: "app",
        password: os.getenv("SMTP_PASSWORD"),
    }, smtp.Message{
        from: smtp.Address{name: "Example", email: "hello@example.com"},
        to: []smtp.Address{smtp.Address{email: "ann@example.net"}},
        subject: "Verify your address",
        text: "Open https://example.com/verify?token=...\n",
    })
}
```

The connection has to switch to TLS 1.3 with STARTTLS. Set `security: .implicit_tls` for port 465, and `.plaintext` for a
server on your own machine.

## Memory Management & GC {#gc}

Heap allocations (`new(T)`, slices, maps, boxed values, and escaped `&local` bindings)
are managed by a concurrent mark-and-sweep GC. Type descriptors carry the exact offsets of the references in heap
objects, derived from the target's data layout. On stacks and in registers, any word that is an address in a heap
object keeps that object, so one that a function no longer uses can live a little longer than it has to.

## Testing & Benchmarking {#testing}

Place unit tests in `*.test.baf` and microbenchmarks in `*.bench.baf` files alongside package code.
`baf test` and `baf bench` search the working directory and its subdirectories.
Pass a directory to search that subtree or a suite file to run just that file's tests or benchmarks.
Directory searches skip hidden subdirectories, directory symlinks, and nested projects.

```baf title="math_extra.test.baf"
import "testing"

fn test_addition(t *testing.T) void {
    t.assert(2 + 2 > 3, "2 + 2 should be more than 3")
    t.equal(2 + 2, 4, "2 + 2")
}
```

`t.equal(got, want, message)` compares values of any type by their contents and shows both if they differ. For long values it shows only the lines that differ:

```text
    app/users.test.baf:12: users (-want +got):
        ...
              name: "Ann"
        -     age: 30
        +     age: 31
            }
        ...
```

A type with a method `equal(other) bool` is compared with that. A struct with private fields needs such a method: without one, `t.equal` fails and names the field.

- `t.run(name, t => { ... })` runs a subtest, which fails and can be skipped on its own.
- `t.temp_dir()` returns a new directory that is removed when the test ends.
- `t.cleanup(f)` calls `f` when the test ends, even after a panic.
- `t.skip(reason)` ends a test that cannot run here. `baf test` counts it separately.
- `t.fuzz(seeds, target)` calls `target` with mutations of the seeds to find panics.

```baf title="files.test.baf"
import (
    "os"
    "testing"
)

fn test_round_trip(t *testing.T) void {
    path := t.temp_dir() + "/data"
    for name, text := range map[str]str{"empty": "", "short": "hello"} {
        t.run(name, t => {
            t.equal(os.write_file(path, []u8(text), 0x180), nil, "write")
            data, err := os.read_file(path)
            t.equal(err, nil, "read")
            t.equal(str(data), text, "contents")
        })
    }
}
```

```baf title="math_extra.bench.baf"
import "bench"

fn bench_alloc(b *bench.B) void {
    b.reset_timer()
    for i := 0; i < b.n; i++ {
        buf := make([]u8, 64)
        _ = buf
    }
}
```
