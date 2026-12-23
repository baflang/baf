# Baf Language for Visual Studio Code

Language support for the [Baf programming language](https://baflang.dev) (`.baf` files).

## Features

- **Syntax Highlighting** (`syntaxes/baf.tmLanguage.json`): keywords (`pub`, `extern`, `intrinsic`, `attr`, `fn`, `type`, `struct`, `interface`, `map`, `range`, `switch`, `case`, `default`, `defer`, `baf`, `comptime`, etc.), `@Attr` / `@pkg.Attr` attribute annotations, primitive types & constraints (`void`, `bool`, `str`, `any`, `comparable`, `i8`–`i64`, `u8`–`u64`, `f32`, `f64`), generic `<...>` type parameters/arguments (including nested generics), closures/function types, variadic `...`, builtins and comptime helpers (`len`, `cap`, `make`, `append`, `new`, `delete`, `copy`, `fields_of`, `elem_of`, `key_of`, `val_of`, `is_*`, `is_same`, `implements`, `has_attr`, `type_attr`), numbers, single-quoted character/byte literals (`'a'`, `'\x08'`), strings with escape and `printf` format placeholder highlighting, and comments.
- **Language Configuration** (`language-configuration.json`): bracket matching, auto-closing pairs, comments, folding markers, and indentation rules (including `case:` / `default:` in `switch` statements).
- **Snippets** (`snippets/baf.json`): `pkg`, `imp`, `fn`, `pfn`, `fnl`, `gfn`, `pgfn`, `meth`, `pmeth`, `struct`, `pstruct`, `gstruct`, `pgstruct`, `attr`, `iface`, `forr`, `fori`, `if`, `ife`, `cif`, `cfor`, `switch`, `switcht`, `defer`, `test`, `pf`.
- **Hover & Completion**: Hover over a struct type to see its full declaration, including its fields. Hover over a field, function, or other named item to see its signature and any leading comments. A field's trailing comment also works as documentation. Hover over a local variable or lambda parameter at its declaration or use to see its resolved type. Inferred lambda parameters also support hover and completion of their fields and methods. Hover over `=>` to see the full signature. Complete local and package declarations, built-ins, and visible members of imported packages and recognized struct or interface types. Use `.` for member suggestions or invoke completion manually.
- **Automatic Imports**: Completion also offers packages that the file does not import, and their members after a `.`. Accepting one adds the import. On save, missing imports are added for names that only one package fits, or that another file of the same package already imports. When several packages fit, use the quick fix (Ctrl+.) on the error to choose. Saving also removes imports that nothing uses, unless the file has a syntax error; `import _ "path"` always stays. To turn these off, set `"source.addMissingImports"` or `"source.removeUnusedImports"` to `"never"` in `"editor.codeActionsOnSave"` for `[baf]`.
- **Package Hover** shows leading `//!` documentation from an imported package when you hover over its namespace, alias, or import path. Markdown code spans and examples are rendered in the hover.
- **Go to Definition** (`F12` or Ctrl+click) opens the declaration of a symbol, including declarations in sibling files and imported packages. Import paths and namespaces open the package source.
- **Rename Symbol** (`F2`) updates the declaration and references in scope, including unopened package files and workspace references to exported symbols. It supports local variables, parameters, import aliases, types, functions, and resolved fields and methods. Renaming an implicit import alias introduces an explicit alias. The editor uses its source index for navigation and rename, so complex inferred types, compile-time reflection, and implicit interface contracts may require additional edits.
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

The extension runs one language server for the window, `baf lsp` of the compiler in the settings, from when the first Baf file is open. It needs a compiler that has this command. The server's log is in the output panel, under "Baf Language Server". The server gives diagnostics, formatting, code actions and the types of variables. The extension's own source index still provides completion, navigation and rename.

Other editors can run `baf lsp` too. It speaks the Language Server Protocol on stdin and stdout and has diagnostics, formatting, the hover types of variables, and the code actions `source.addMissingImports` and `source.removeUnusedImports`.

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

Package hover, completion, definition navigation, and rename use the compiler's `baf resolve-import` command. The extension resolves imports from the importing file's directory so that each file uses the nearest `baf.toml`.

Run the extension's language feature tests with `npm test` in `vscode-extension/`.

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
