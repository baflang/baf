# Baf

Baf is a statically typed, compiled, garbage-collected language. See the [Quick Start](https://baflang.dev/#quick-start) for the prebuilt installer.

After installing Baf, create and run a project.

```sh
baf new hello
cd hello
baf run
```

## Build from source

Baf builds on Linux x86-64 and ARM64. Install CMake 3.28 or newer, Ninja, a C++23 compiler and standard library, and the toml++ headers. You also need the LLVM and LLD development packages and matching LLVM tools (`clang++`, `llvm-link`, and `llvm-ar`).

```sh
git clone https://github.com/baflang/baf.git
cd baf
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target baf
./build/compiler/baf version
```

If CMake cannot find LLVM or LLD, pass `-DLLVM_DIR=/path/to/lib/cmake/llvm` and `-DLLD_DIR=/path/to/lib/cmake/lld` to the configure command.

From the repository root, use the built compiler to typecheck an example, run the JSON package tests, and benchmark slice sorting.

```sh
./build/compiler/baf check tests/e2e/fibonacci.baf
./build/compiler/baf test std/encoding/json
./build/compiler/baf bench std/slices
```

To install the compiler and standard library from the checkout, run the source installer. It uses the existing `build/` directory and defaults to `$HOME/.local` for installation. Set `PREFIX` to install elsewhere.

```sh
./compiler/install.sh
export PATH="$HOME/.local/bin:$PATH"
baf version
```

## Formatting

Run `baf fmt` to format the current directory recursively in place, or pass
specific files and directories. Use `baf fmt --check` to check formatting
without changing files.

```sh
baf fmt
baf fmt std/log tests/e2e/fibonacci.baf
baf fmt --check std
baf fmt --stdin < tests/e2e/fibonacci.baf
```

The formatter uses tabs for indentation, aligns struct fields within sections,
adds trailing commas to multiline lists, and ensures each file ends with a
newline. The VS Code extension formats Baf files on save by default.

## Build cache

Both build profiles reuse compiled object files from previous successful builds when the resolved sources, dependencies, compiler, and target are unchanged. The linker still produces the requested executable, and `baf run`, `baf test` and `baf bench` still execute it normally.

The cache lives under `$XDG_CACHE_HOME/baf` (defaulting to `~/.cache/baf`). Set `BAF_CACHE_DIR` to use another cache directory, or `BAF_CACHE_DIR=off` to disable caching. Cached objects can be removed at any time.

## Releases

Pushing a Git tag of the form `vMAJOR.MINOR.PATCH` builds and publishes a GitHub release, then updates [baflang.dev](https://baflang.dev) to its docs. The tag supplies the compiler version and archive names. Source builds derive their version from Git when CMake configures, falling back to `0.0.0-dev` if Git metadata is unavailable.

## Preview the documentation

The site in `docs/` is built with [Baffin](https://baffindev.github.io/baffin/) 0.0.2 or later. `tools/build_docs.py` uses the Baf parser to read public declarations from `std/`, generates the standard library reference data, and builds the site into `build/site`. Rerun it after changing `std/`; `baffin serve docs` reloads changes to `docs/` on its own. See the [standard library documentation conventions](std/README.md) for how to add package and API descriptions.

[baflang.dev](https://baflang.dev) shows the docs from the latest release, and [baflang.dev/master](https://baflang.dev/master/) shows the docs from `master`. `install.sh` is always served from `master`.

```sh
python3 tools/build_docs.py
baffin serve docs
```

## License

Baf is available under the [MIT License](LICENSE).
