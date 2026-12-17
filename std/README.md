# Baf Standard Library

The website reference is generated from the Baf source files in this directory. Each package's import path comes from its directory relative to `std/`. [Standard library reference](https://baflang.dev/stdlib.html)

Start a source file with `//!` comments to describe its package. Put consecutive `//` comments directly above a public declaration to describe its behavior. For an annotated declaration, place the comments above the annotation. Use a comment line with no text for a paragraph break, backticks for inline code, and fenced Baf code blocks for examples.

For files ending in `.<os>.baf` or `.<os>_<arch>.baf`, the reference labels package and declaration comments with that target. Each declaration uses the comments in its own file. Put package notes that apply to all targets in a shared source file.

Use `python3 tools/build_docs.py` from the repository root to preview changes. The build requires Python 3 and a C++23 compiler and standard library. Set `CXX` to select a different compiler. Serve the generated site with `python3 -m http.server --directory build/site`.
