#!/usr/bin/env python3
"""Prints a shell script that runs the Quick Start of the published site.

The commands come from the pages themselves, so the script does what a reader
does. A page that no longer has one of the code blocks below is an error.

    python3 tools/quick_start.py > quick-start.sh
    docker run --rm -v "$PWD:/work:ro" debian:stable-slim sh -c '
        apt-get update && apt-get install -y ca-certificates curl
        sh /work/quick-start.sh'
"""

import argparse
from html.parser import HTMLParser
import shlex
import sys
import time
from urllib.error import URLError
from urllib.request import Request, urlopen

# The page and title of each code block, and what its commands must print.
BLOCKS = [
    ("/", "Install Baf", "baf "),
    ("/guide/", "New project", ""),
    ("/guide/", "Run", "Hello, world!"),
    ("/guide/", "Check & Build", "Hello, world!"),
]


class CodeBlocks(HTMLParser):
    """Collects the text of each code block of a page under its title."""

    def __init__(self):
        super().__init__()
        self.blocks = {}
        self.title = None
        self.target = None

    def handle_starttag(self, tag, attrs):
        if tag == "div" and ("class", "code-header") in attrs:
            self.title = ""
        elif tag == "span" and self.title == "":
            self.target = "title"
        elif tag == "code" and self.title:
            self.target = "code"
            # The first block with a title is the one of the Quick Start.
            self.is_new = self.title not in self.blocks
            if self.is_new:
                self.blocks[self.title] = ""

    def handle_endtag(self, tag):
        if tag == "span" and self.target == "title":
            self.target = None
        elif tag == "code" and self.target == "code":
            self.target = None
            self.title = None

    def handle_data(self, data):
        if self.target == "title":
            self.title += data
        elif self.target == "code" and self.is_new:
            self.blocks[self.title] += data


def code_blocks(page):
    parser = CodeBlocks()
    parser.feed(page)
    parser.close()
    return parser.blocks


def fetch(url):
    # The site refuses the default user agent of Python.
    request = Request(url, headers={"User-Agent": "baf-quick-start"})
    for attempt in range(4):
        try:
            with urlopen(request, timeout=30) as response:
                return response.read().decode()
        except URLError as error:
            if attempt == 3:
                sys.exit(f"cannot fetch {url}: {error}")
            time.sleep(5)


def script(pages, site, installer=None, version=None):
    """Returns the script for pages, which maps the path of each to its HTML."""
    lines = [
        "set -eu",
        'output="$(mktemp)"',
        # Commands run without a condition around them, which would turn off set -e.
        """trap 'status=$?; [ "$status" = 0 ] || cat "$output"' EXIT""",
        'cd "$(mktemp -d)"',
    ]
    blocks = {path: code_blocks(page) for path, page in pages.items()}
    for path, title, expected in BLOCKS:
        commands = blocks[path].get(title, "").strip()
        if not commands:
            sys.exit(f"{site}{path} has no code block '{title}'")
        if title == "Install Baf":
            if installer:
                published = f"curl -fsSL {site}/install.sh | sh"
                if published not in commands:
                    sys.exit(f"{site}{path} does not run '{published}'")
                commands = commands.replace(published, f"sh {shlex.quote(installer)}")
            if version:
                expected = f"baf {version} "
        lines.append(f"echo {shlex.quote(f'== {title}')}")
        # A redirected group, unlike a pipe, keeps the directory and PATH it sets.
        lines += ["{", commands, '} >"$output" 2>&1']
        if expected:
            lines.append(
                f'grep -qF -- {shlex.quote(expected)} "$output" || '
                f"{{ echo {shlex.quote(f'{title} did not print: {expected}')} >&2; exit 1; }}"
            )
        lines.append('cat "$output"')
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--site", default="https://baflang.dev")
    parser.add_argument("--installer", help="path of an installer to run instead of the published one")
    parser.add_argument("--version", help="the version of Baf that must be installed")
    args = parser.parse_args()
    site = args.site.rstrip("/")
    pages = {path: fetch(site + path) for path in {path for path, _, _ in BLOCKS}}
    sys.stdout.write(script(pages, site, args.installer, args.version))


if __name__ == "__main__":
    main()
