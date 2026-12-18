"""Stage the static site and generate the standard library reference."""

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
SITE = ROOT / "build" / "site"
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
    return dict(title=title, page="Stdlib", url=f"./stdlib.html#{quote(anchor)}", desc=short_description(description))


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
    navigation = []
    sections = []
    search = []
    for path, package in sorted(packages.items()):
        package_id = escape(path, quote=True)
        package_anchor = quote(path)
        navigation.append(f'<a href="#{package_anchor}">{package_id}</a>')
        heading = f'<h2 id="{package_id}"><code>{package_id}</code></h2>'
        intro = "\n\n".join(package["docs"].get("", []))
        search.append(search_result(path, path, intro))
        sections.append(f'<section aria-labelledby="{package_id}">{heading}\n{render_prose(intro)}')
        for target, notes in sorted(package["docs"].items()):
            if target:
                anchor = f"{path}@{target}"
                intro = "\n\n".join(notes)
                sections.append(
                    f'<div id="{escape(anchor)}" class="api-source"><span>{target_label(target)}</span></div>'
                    f"{render_prose(intro)}"
                )
                search.append(search_result(path, anchor, intro, target))

        for name, variants in sorted(package["symbols"].items(), key=lambda item: item[0].casefold()):
            symbol = f"{path}.{name}"
            sections.append(f'<h3 class="api-symbol" id="{escape(symbol)}"><code>{escape(name)}</code></h3>')
            for signature, doc, target, source_url in variants:
                anchor = f"{symbol}@{target}" if target else symbol
                target_attr = f' id="{escape(anchor)}"' if target else ""
                label = f"<span>{target_label(target)}</span>" if target else ""
                sections.append(
                    f'<div class="api-source"{target_attr}>{label}<a href="{source_url}">Source</a></div>'
                    f'<pre class="api-signature"><code>{escape(signature)}</code></pre>'
                    f"{render_prose(doc)}"
                )
                search.append(search_result(symbol, anchor, doc or signature, target))
        sections.append("</section>")
    return "\n        ".join(navigation), "\n      ".join(sections), search


def main():
    with tempfile.TemporaryDirectory() as temporary:
        executable = Path(temporary) / "stdlib_exports"
        compile_extractor(executable)
        packages = read_packages(executable)
    navigation, reference, search = render_reference(packages)

    template = (ROOT / "tools" / "stdlib.html").read_text(encoding="utf-8")
    html = template.replace("<!-- PACKAGES -->", navigation).replace("<!-- REFERENCE -->", reference)
    shutil.copytree(ROOT / "docs", SITE, dirs_exist_ok=True)
    shutil.copyfile(ROOT / "install.sh", SITE / "install.sh")
    (SITE / "stdlib.html").write_text(html, encoding="utf-8")
    (SITE / "assets" / "stdlib-search.js").write_text(
        "// Generated by tools/build_docs.py.\n"
        f"globalThis.BAF_STDLIB_SEARCH = {json.dumps(search, indent=2)};\n",
        encoding="utf-8",
    )
    print(f"Built the site with {len(packages)} standard library packages in {SITE.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
