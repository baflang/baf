#!/bin/sh
# Lists the .baf files of the repository that `baf fmt` would change, and fails
# if there are any. With --fix, formats them.
#
# Leaves out tests/errors, whose cases are not formatted; see tests/README.md.
set -eu

cd "$(dirname "$0")/.."

check=--check
if [ "${1:-}" = --fix ]; then
    check=
fi

find . \( -path ./build -o -path ./tests/errors -o -name '.?*' \) -prune \
    -o -type f -name '*.baf' -print0 |
    xargs -0 "${BAF:-./build/baf}" fmt $check --
