# Debug information and stack traces

Status: implemented (December 2026).

Baf binaries carry DWARF, so gdb can step through Baf source and show
variables, and a panic prints the stack below the place it names:

```
panic: index out of range [-1] with length 0
    at app/stack.baf:14:9 in Stack.top
    at app/stack.baf:20:10 in depth
    at app/main.baf:39:27 in run.func2
    at app/main.baf:38:31 in run.func1
    at app/main.baf:39:10 in run
    at app/main.baf:55:6 in main
```

The first `at` line is the panic's location, as before
([source-location.md](source-location.md)). The lines below it come from
walking the stack at run time.

## What the compiler emits

[llvm_debug_info.cpp](../compiler/src/codegen/llvm_debug_info.cpp)

- **One compile unit per package directory.** Its name is the import path of
  the package's first file (`net/http/server.baf`) and its compilation
  directory is the package's real absolute directory. Files are named by their
  base name in that directory, so gdb finds the sources.
- **DWARF 4**, so the runtime's reader needs only plain string and address
  forms.
- **Debug builds** describe functions, parameters, local variables (in their
  allocas, GC frame slots or heap boxes), closure captures, lexical blocks, and
  types: integers, floats, `bool`, `str` and slices as `{data, len[, cap]}`,
  pointers, fixed arrays, structs with their fields, maps as opaque pointers,
  and interfaces and function values as `{type, data}` and `{fn, env}`.
- **Optimized builds** describe functions, inlined calls and lines, but not
  variables or types. This is still `FullDebug` emission: LLVM's
  `LineTablesOnly` leaves out functions that have no inlined calls, which
  would leave the trace with only mangled symbol names.
- Function names are the source names (`get`, `Stack.top`, `run.func1`), with
  no linkage name, so gdb shows them and `break Stack.top` works.
- Prologue code (frame setup, parameter stores) has no line, so a breakpoint
  on a function stops after its parameters are stored.
- Every function is compiled with `"frame-pointer"="all"`, and so is the C++
  runtime (`-fno-omit-frame-pointer`).

Two details keep traces accurate in optimized code:

- Check panics (`baf_rt_bounds_panic` and the others) and `panic` are
  `nomerge`. When LLVM merges two identical calls, the merged call gets line 0.
- Calls from `__baf_entry` (no debug info) to `main` and the tests are
  `noinline`. Inlining into a function without debug info drops the inlined
  code's locations.

A pass at the end (`finish_debug_info`) gives each call without a location
the location of the instruction before it, or line 0. The verifier requires
this for calls between functions with debug info. The pass also removes
locations that code emitted for one function borrowed from another.

## How the runtime prints the trace

[trace.cpp](../runtime/src/trace.cpp)

1. `baf_rt_traceback(loc)` is called after the panic message, from
   `runtime.finish` (check panics), `finish_panic` (`panic`), the GC and slice
   panics, and the stack overflow handler (from the faulting registers).
2. It walks the chain of frame pointers. Each frame record holds the caller's
   frame pointer and the return address. The walk stops at a zero frame
   pointer (`_start` and new task stacks clear it) or at a record that does not
   move up the stack.
3. It maps `/proc/self/exe` read-only and finds `.debug_info`,
   `.debug_abbrev`, `.debug_line`, `.debug_str` and `.debug_ranges`. The
   load bias is `__ehdr_start` minus the link address of the first segment.
4. For each return address minus one, it finds the compile unit whose ranges
   contain it. It collects the chain of `DW_TAG_subprogram` and
   `DW_TAG_inlined_subroutine` entries that contain the address, and runs the
   unit's line program for the file, line and column. One address can
   produce several frames: the innermost inlined call at the line table's
   position, and each enclosing function at the `DW_AT_call_*` position of the
   call inlined into it.
5. A directory maps back to an import path through the compile unit whose
   `DW_AT_comp_dir` is that directory.

Frames are left out of the trace in three cases:

- Frames up to and including the one the panic message already named. That
  frame is in the same file and at the same line, or in the same function. A
  deferred call names its `defer` statement, though it runs at the function's
  end. For a tracked function, the frames inside it are left out too.
- Frames in `std/runtime`.
- Frames without debug info: the C++ runtime, wrappers and thunks.

A deep stack shows its first 100 and last 20 return addresses, with
`... N frames elided ...` between them.

The trace reader does not allocate. It runs on the overflow handler's 64 KiB
signal stack, and its tables are in `.bss`. One trace prints at a time: a
second thread that panics meanwhile waits for the first to exit.

## Cost

Measured on the benchmarks at `--optimized` against the previous compiler
(December 2026):

| Benchmark | `.text` before | `.text` after | Debug sections | File before | File after |
| :--- | ---: | ---: | ---: | ---: | ---: |
| sort | 69,608 | 81,272 | 23,061 | 100,888 | 139,096 |
| json | 144,871 | 160,004 | 72,599 | 205,064 | 298,224 |
| regexp | 166,279 | 177,076 | 92,865 | 227,264 | 337,056 |
| hashmap_churn | 62,903 | 74,468 | 19,241 | 93,560 | 127,320 |
| matmul | 50,201 | 61,638 | 11,702 | 76,104 | 101,896 |
| binary_trees | 49,641 | 61,350 | 12,371 | 75,736 | 102,456 |
| hashmap | 59,097 | 70,678 | 16,100 | 87,704 | 118,168 |

- **Code:** about 10.8 KB of trace reader, built with `-Os`. On top of that,
  frame pointers and unmerged panic calls add 1–2% of a program's own code.
- **Debug sections** are not loaded at run time. `baf build --strip`, or
  `strip = true` in the root project's `[build]` table, leaves them out
  (lld `--strip-debug`), as does the `strip` tool. A stripped binary still
  panics with its message and location, then
  `(no stack trace: the program was built without debug info)`.
- **Run time:** no consistent change. Medians across the benchmarks were
  within −2% to +3.4%. Repeated runs on this machine vary by about ±5%, with
  or without frame pointers.
- **Compile time:** optimized builds take 0–7% longer. Debug builds, with
  variables and types, take 8–27% longer (json: 0.22 s to 0.28 s). Their
  debug sections add 50–160 KB.

## Not done yet

- **aarch64** is untested. It uses the same frame record layout, and the
  signal handler reads x29 and pc from `uc_mcontext`.
- **Absolute paths.** Debug info names real directories, as C compilers do.
  The `Location` strings in the program stay relative. A `--trim-paths`
  option could rewrite the directories.
- **gdb pretty-printers** for `str`, slices, maps and interfaces. Today gdb
  shows `str` and slices as their fields: `p *s.data@s.len` prints a slice's
  elements.
- **Variables in optimized builds**, which would need `dbg.value` tracking
  through the GC storage passes.
- **Frames hidden by optimization.** Tail calls and recursion that LLVM turns
  into loops leave no frame.
- **A trace for errors returned from `main`**, which do not panic.
