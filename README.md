# Baf

Baf is a statically typed, compiled, garbage-collected language. See the [Quick Start](https://baflang.dev/#quick-start) for the prebuilt installer.

After installing Baf, create and run a project.

```sh
baf new hello
cd hello
baf run
```

## Build from source

Baf is written in Baf and builds on Linux x86-64 and ARM64. Install the development packages of LLVM 23 and LLD 23, and the C library's. The first build also downloads a released Baf compiler, which then compiles this one; set `BAF_SEED` to use an installed one instead.

```sh
git clone https://github.com/baflang/baf.git
cd baf
./compiler/build.sh
./build/baf version
```

On macOS on Apple silicon, install Apple's command line tools and Homebrew's `llvm` and `lld`. There is no macOS release to build with yet, so make the first compiler on Linux and link it on the Mac:

```sh
./compiler/bootstrap_macos.sh compile build/bootstrap      # on Linux, after build.sh
./compiler/bootstrap_macos.sh link build/bootstrap         # on the Mac, with that directory
BAF_SEED=build/bootstrap/bin/baf ./compiler/build.sh       # on the Mac
```

If `llvm-config` is not in `PATH`, set `LLVM_CONFIG` to its path. `./compiler/build.sh --debug` builds a debug compiler. See [compiler/build.sh](compiler/build.sh) for more settings and [design/self-hosting.md](design/self-hosting.md) for how the bootstrap works.

From the repository root, use the built compiler to typecheck an example, run the JSON package tests, run every test, and benchmark slice sorting.

```sh
./build/baf check tests/e2e/fibonacci.baf
./build/baf test std/encoding/json
./build/baf test
./build/baf bench std/slices
```

To install the compiler and standard library from the checkout, run the source installer. It installs to `$HOME/.local`, or to `PREFIX` if that is set.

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

In this repository, use `./tools/check_format.sh` instead, which CI runs. It
checks every file but the cases in `tests/errors`, and formats them with `--fix`.

The formatter uses tabs for indentation, aligns struct fields within sections,
adds trailing commas to multiline lists, and ensures each file ends with a
newline. The VS Code extension formats Baf files on save by default.

## Build cache

Both build profiles reuse compiled object files from previous successful builds when the resolved sources, dependencies, compiler, and target are unchanged. The linker still produces the requested executable, and `baf run`, `baf test` and `baf bench` still execute it normally.

The cache lives under `$XDG_CACHE_HOME/baf` (defaulting to `~/.cache/baf`). Set `BAF_CACHE_DIR` to use another cache directory, or `BAF_CACHE_DIR=off` to disable caching. Cached objects can be removed at any time. An installation has the compiled runtime next to its standard library; without it, the first build compiles the runtime and caches it.

## Releases

Pushing a Git tag of the form `vMAJOR.MINOR.PATCH` builds and publishes a GitHub release, then updates [baflang.dev](https://baflang.dev) to its docs. The tag supplies the compiler version and archive names. Source builds derive their version from Git, falling back to `0.0.0-dev` if Git metadata is unavailable.

## Preview the documentation

The site in `docs/` is built with [Baffin](https://baffindev.github.io/baffin/) 0.0.1 or later. [tools/build_docs](tools/build_docs/main.baf) uses the Baf parser to read public declarations from `std/`, generates the data of the standard library reference and the homepage examples, and builds the site into `build/site`. Rerun it after changing `std/`, `docs/showcase/` or `install.sh`; `baffin serve docs` reloads other changes to `docs/` on its own. See the [standard library documentation conventions](std/README.md) for how to add package and API descriptions.

[baflang.dev](https://baflang.dev) shows the docs from the latest release, and [baflang.dev/master](https://baflang.dev/master/) shows the docs from `master`. `install.sh` is always served from `master`.

```sh
./build/baf run tools/build_docs
baffin serve docs
```

## License

Baf is available under the [MIT License](LICENSE). Releases also contain LLVM, LLD, musl and other software, under the licenses in [THIRD-PARTY-NOTICES.txt](compiler/THIRD-PARTY-NOTICES.txt).
