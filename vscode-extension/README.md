# Baf Language for Visual Studio Code

Language support for the [Baf programming language](https://baflang.dev) (`.baf` files).

## Features

- **Syntax Highlighting** (`syntaxes/baf.tmLanguage.json`): keywords (`pub`, `extern`, `intrinsic`, `attr`, `fn`, `type`, `struct`, `interface`, `map`, `range`, `switch`, `case`, `default`, `defer`, `baf`, `comptime`, etc.), `@Attr` / `@pkg.Attr` attribute annotations, primitive types & constraints (`void`, `bool`, `str`, `any`, `comparable`, `i8`–`i64`, `u8`–`u64`, `f32`, `f64`), generic `<...>` type parameters/arguments (including nested generics), closures/function types, variadic `...`, builtins and comptime helpers (`len`, `cap`, `make`, `append`, `new`, `delete`, `copy`, `fields_of`, `elem_of`, `key_of`, `val_of`, `is_*`, `is_same`, `implements`, `has_attr`, `type_attr`), numbers, single-quoted character/byte literals (`'a'`, `'\x08'`), strings with escape and `printf` format placeholder highlighting, and comments.
- **Language Configuration** (`language-configuration.json`): bracket matching, auto-closing pairs, comments, folding markers, and indentation rules (including `case:` / `default:` in `switch` statements).
- **Snippets** (`snippets/baf.json`): `pkg`, `imp`, `fn`, `pfn`, `fnl`, `gfn`, `pgfn`, `meth`, `pmeth`, `struct`, `pstruct`, `gstruct`, `pgstruct`, `attr`, `iface`, `forr`, `fori`, `if`, `ife`, `cif`, `cfor`, `switch`, `switcht`, `defer`, `test`, `pf`.
- **Hover, Signature Help & Completion**: Powered directly by `baf lsp`. Hover over structs, interfaces, enums, aliases, fields, functions, methods, variables, or lambda `=>` arrows to see signatures, resolved types, and leading/trailing doc comments. Signature help shows active parameter hints inside calls (including variadic clamping). Completion offers scope locals, package declarations, struct/interface/enum members, struct literal fields, `.variant` enum shorthands, built-ins, and auto-imports.
- **Automatic Imports**: Completion also offers packages that the file does not import, and their members after a `.`. Accepting one adds the import. On save, missing imports are added for names that only one package fits, or that another file of the same package already imports. When several packages fit, use the quick fix (Ctrl+.) on the error to choose. Saving also removes imports that nothing uses, unless the file has a syntax error; `import _ "path"` always stays. To turn these off, set `"source.addMissingImports"` or `"source.removeUnusedImports"` to `"never"` in `"editor.codeActionsOnSave"` for `[baf]`.
- **Package Hover** shows leading `//!` documentation from an imported package when you hover over its namespace, alias, or import path. Markdown code spans and examples are rendered in the hover.
- **Navigation & Symbols**: Go to Definition (`F12`), Go to Type Definition, Go to Implementation (interface <-> implementing types/methods), Find All References, Document Outline, Workspace Symbol Search, and Semantic Tokens are all served by `baf lsp`.
- **Rename Symbol** (`F2`) updates the declaration and references across the file, package, and workspace (including unopened files and target-specific platform siblings like `*.linux.baf` / `*.darwin.baf`). Renaming an implicit import alias introduces an explicit alias.
- **Formatting**: Formats Baf files like `baf fmt` on save and through VS Code’s Format Document command. Disable automatic formatting with the Baf language setting `editor.formatOnSave`.
- **Diagnostics & Commands**:
  - Compiler diagnostics update as you edit, including unsaved changes in other open Baf files. Diagnostics also run on open and save.
  - Test files (`*.test.baf`) have CodeLens links to run file or package tests. Benchmark files (`*.bench.baf`) have links to run file or package benchmarks. Package actions run only the current package.
  - `Baf: Check Current File` (`baf.check`)
  - `Baf: Run Current File` (`baf.run`)
  - `Baf: Run Package Tests` (`baf.test`)
  - `Baf: Run File Tests` (`baf.testFile`)
  - `Baf: Run Package Benchmarks` (`baf.bench`)
  - `Baf: Run File Benchmarks` (`baf.benchFile`)
  - Problem matcher `"baf"` for tasks.

## Language server

The extension runs one language server for the window, `baf lsp` of the compiler in the settings, from when the first Baf file is open. It needs a compiler that has this command. The server's log is in the output panel, under "Baf Language Server".

Other editors can run `baf lsp` too. It speaks the Language Server Protocol on stdin and stdout with diagnostics, formatting, hover, completion, signature help, go-to-definition, go-to-type-definition, go-to-implementation, references, document and workspace symbols, semantic tokens, rename, incremental sync, and import code actions (`source.addMissingImports`, `source.removeUnusedImports`, and quick fixes).

## Settings

- `baf.compilerPath`: Path to the `baf` executable (defaults to `baf`; auto-detects `build/baf` inside the workspace when left as `baf`).
- `baf.stdDir`: Path to `std/` (`BAF_STD_DIR`; auto-detected from workspace if empty).
- `baf.runtimeLib`: Path to `libbaf_runtime.a` (`BAF_RUNTIME_LIB`; auto-detected from workspace if empty).
- `baf.checkOnSave`: Run `baf check` automatically when opening or saving `.baf` files (default `true`).
- `baf.checkOnChange`: Check unsaved `.baf` buffers after a short pause in typing (default `true`).

## Running & Installing Locally

Build the `.vsix` package and install it into VS Code:

```bash
./vscode-extension/install.sh
```

The script needs Node.js and npm, and installs the libraries that the extension uses.

Run the extension's tests with `npm test` in `vscode-extension/`.

Build Baf with `./compiler/build.sh`. The extension picks up `build/baf` when this repository is the workspace root. For other workspaces, install the updated compiler with `./compiler/install.sh` or set `baf.compilerPath` to the updated binary.

To install into a different VS Code-compatible CLI (such as `codium` or `cursor`), override `CODE_BIN`:

```bash
CODE_BIN=codium ./vscode-extension/install.sh
```

Launch an Extension Development Host directly from this repository:

```bash
(cd vscode-extension && npm ci)
code --extensionDevelopmentPath="$PWD/vscode-extension"
```

Or symlink it into your local VS Code extensions directory:

```bash
ln -s "$(pwd)/vscode-extension" ~/.vscode/extensions/baf-lang
```

To package a `.vsix` archive:

```bash
cd vscode-extension && npx @vscode/vsce package
```
