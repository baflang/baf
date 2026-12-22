"""Generate the standard library reference and homepage examples, and build the site with Baffin."""

import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
import tempfile
from collections import defaultdict
from html import escape
from pathlib import Path
from urllib.parse import quote


ROOT = Path(__file__).resolve().parent.parent
STD = ROOT / "std"
DOCS = ROOT / "docs"
SITE = ROOT / "build" / "site"
SITE_URL = "https://baflang.dev"
ROOT_RELATIVE_LINK = re.compile(r'(<[^<>]*\s(?:href|src)=")/(?!/)')
TARGET_SUFFIX = re.compile(r".+\.(?P<target>(?:linux|darwin|windows)(?:_(?:x86_64|aarch64))?)")


def compile_extractor(executable):
    frontend = ROOT / "compiler" / "src"
    subprocess.run(
        [
            *shlex.split(os.environ.get("CXX", "c++")),
            "-std=c++23",
            "-I", frontend,
            ROOT / "tools" / "stdlib_exports.cpp",
            frontend / "lexer" / "lexer.cpp",
            *sorted((frontend / "parser").glob("*.cpp")),
            "-o", executable,
        ],
        check=True,
    )


def comment_lines(lines, marker):
    for line in lines:
        line = line.lstrip()
        if not line.startswith(marker) or (marker == "//" and line.startswith("//!")):
            break
        yield line[len(marker):].removeprefix(" ")


def declaration_doc(source, offset):
    previous_lines, _, indentation = source[:offset].decode("utf-8").rpartition("\n")
    if indentation.strip():
        return ""
    lines = list(comment_lines(reversed(previous_lines.split("\n")), "//"))
    return "\n".join(reversed(lines)).strip()


def render_prose(text):
    blocks = []
    for index, part in enumerate(re.split(r"^```(?:baf)?[ \t]*$", text, flags=re.MULTILINE)):
        if index % 2:
            code = escape(part.strip("\n"))
            blocks.append(
                '<div class="code-block"><div class="code-header"><span>Baf</span>'
                '<button class="copy-btn" type="button">Copy</button></div>'
                f'<pre><code class="language-baf">{code}</code></pre></div>'
            )
            continue
        for paragraph in re.split(r"\n[ \t]*\n", part.strip()):
            if paragraph:
                inline = re.split(r"`([^`\n]+)`", " ".join(paragraph.splitlines()))
                blocks.append("<p>" + "".join(
                    f"<code>{escape(segment)}</code>" if i % 2 else escape(segment)
                    for i, segment in enumerate(inline)
                ) + "</p>")
    return "\n".join(blocks)


def short_description(text):
    return " ".join(text.split("\n\n", 1)[0].replace("`", "").split())


def target_label(target):
    return target.replace("_", " ", 1)


def search_result(title, anchor, description, target=""):
    if target:
        title += f" ({target_label(target)})"
    return dict(title=title, page="Stdlib", url=f"./stdlib/#{quote(anchor)}", desc=short_description(description))


def read_packages(executable):
    packages = defaultdict(lambda: {"docs": defaultdict(list), "symbols": defaultdict(list)})
    revision = quote(os.environ.get("GITHUB_SHA", "master"), safe="")
    for path in sorted(STD.rglob("*.baf")):
        if path.name.endswith((".test.baf", ".bench.baf")):
            continue

        package = packages[path.parent.relative_to(STD).as_posix()]
        source = path.read_bytes()
        match = TARGET_SUFFIX.fullmatch(path.stem)
        target = match["target"] if match else ""
        intro = "\n".join(comment_lines(source.decode("utf-8").lstrip().split("\n"), "//!"))
        if intro.strip():
            package["docs"][target].append(intro.strip())

        records = subprocess.check_output([executable, path], text=True)
        for record in records.splitlines():
            name, doc_offset, line, (start, end), *type_members = json.loads(record)
            signature = source[start:end].decode("utf-8")
            if type_members:
                for member in type_members[0]:
                    if member is None:
                        signature += "\n    // package-private fields"
                    else:
                        first, last = member
                        signature += "\n    " + source[first:last].decode("utf-8")
                signature += "\n}"
            source_url = (
                f"https://github.com/baflang/baf/blob/{revision}/"
                f"{quote(path.relative_to(ROOT).as_posix())}#L{line}"
            )
            package["symbols"][name].append(
                (signature, declaration_doc(source, doc_offset), target, source_url)
            )
    # std/runtime is compiled into every program and has no public declarations.
    return {path: package for path, package in packages.items() if package["symbols"]}


def render_reference(packages):
    """Return the data behind docs/templates/stdlib.html and the search entries."""
    reference = []
    search = []
    for path, package in sorted(packages.items()):
        intro = "\n\n".join(package["docs"].get("", []))
        search.append(search_result(path, path, intro))
        notes = []
        for target, texts in sorted(package["docs"].items()):
            if target:
                anchor = f"{path}@{target}"
                note = "\n\n".join(texts)
                notes.append(dict(anchor=anchor, target=target_label(target), doc=render_prose(note)))
                search.append(search_result(path, anchor, note, target))

        symbols = []
        for name, variants in sorted(package["symbols"].items(), key=lambda item: item[0].casefold()):
            symbol = f"{path}.{name}"
            rendered = []
            for signature, doc, target, source_url in variants:
                anchor = f"{symbol}@{target}" if target else symbol
                rendered.append(dict(
                    anchor=anchor,
                    target=target_label(target),
                    source_url=source_url,
                    signature=signature,
                    doc=render_prose(doc),
                ))
                search.append(search_result(symbol, anchor, doc or signature, target))
            symbols.append(dict(name=name, anchor=symbol, variants=rendered))
        reference.append(dict(path=path, href=f"#{quote(path)}", intro=render_prose(intro), notes=notes, symbols=symbols))
    return reference, search


def read_showcase():
    """Return the homepage slideshow: docs/showcase/<position>-<title>.baf, in order."""
    return [
        dict(title=path.stem.split("-", 1)[1], code=path.read_text(encoding="utf-8").rstrip("\n"))
        for path in sorted((DOCS / "showcase").glob("*.baf"), key=lambda path: int(path.stem.split("-", 1)[0]))
    ]


def move_links_to_master():
    """Point root-relative links at /master/, since Baffin's --base-url leaves them unchanged."""
    for path in SITE.rglob("*.html"):
        html = path.read_text(encoding="utf-8")
        path.write_text(ROOT_RELATIVE_LINK.sub(r"\1/master/", html), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--master", action="store_true", help="build the master docs, served from /master/")
    master = parser.parse_args().master

    baffin = shutil.which("baffin")
    if not baffin:
        raise SystemExit("baffin is not in PATH; see https://baffindev.github.io/baffin/ to install it")

    with tempfile.TemporaryDirectory() as temporary:
        executable = Path(temporary) / "stdlib_exports"
        compile_extractor(executable)
        packages = read_packages(executable)
    reference, search = render_reference(packages)

    # These generated inputs are ignored by Git.
    (DOCS / "data").mkdir(exist_ok=True)
    (DOCS / "data" / "stdlib.json").write_text(json.dumps({"packages": reference}), encoding="utf-8")
    (DOCS / "data" / "showcase.json").write_text(json.dumps({"snippets": read_showcase()}), encoding="utf-8")
    (DOCS / "data" / "build.json").write_text(json.dumps({"master": master}), encoding="utf-8")
    (DOCS / "static" / "assets" / "stdlib-search.js").write_text(
        "// Generated by tools/build_docs.py.\n"
        f"globalThis.BAF_STDLIB_SEARCH = {json.dumps(search, indent=2)};\n",
        encoding="utf-8",
    )
    shutil.copyfile(ROOT / "install.sh", DOCS / "static" / "install.sh")

    command = [baffin, "build", DOCS, "--clean"]
    if master:
        command += ["--base-url", f"{SITE_URL}/master"]
    subprocess.run(command, check=True)
    if master:
        move_links_to_master()
    print(f"Built the site with {len(packages)} standard library packages in build/site")


if __name__ == "__main__":
    main()
