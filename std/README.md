# Baf Standard Library

The website reference is generated from the Baf source files in this directory. Each package's import path comes from its directory relative to `std/`. [Standard library reference](https://baflang.dev/stdlib/)

Start a source file with `//!` comments to describe its package. Put consecutive `//` comments directly above a public declaration to describe its behavior. For an annotated declaration, place the comments above the annotation. Use a comment line with no text for a paragraph break, backticks for inline code, and fenced Baf code blocks for examples.

For files ending in `.<os>.baf` or `.<os>_<arch>.baf`, the reference labels package and declaration comments with that target. Each declaration uses the comments in its own file. Put package notes that apply to all targets in a shared source file.

Use `python3 tools/build_docs.py` from the repository root to preview changes. The build requires Python 3, [Baffin](https://baffindev.github.io/baffin/) 0.0.2 or later, and a Baf compiler. Set `BAF` to select a different one than `build/baf` or the one in `PATH`. Then run `baffin serve docs` to serve the site with live reload.

## ACME and automatic certificates

- `net/acme` — ACME v2 protocol client (RFC 8555, EAB, key rollover, TLS-ALPN-01 helpers, ARI RFC 9773, ACME profiles).
- `net/acme/autocert` — Automatic certificate manager, `DirCache`, `http-01` / `tls-alpn-01` / `dns-01` (RFC 2136 TSIG) challenge solvers, ARI renewal scheduler, and `http.Server` integration. See [docs/content/autocert.md](../docs/content/autocert.md) for deployment and migration guidance.
