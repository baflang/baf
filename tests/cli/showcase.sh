#!/usr/bin/env bash
# The homepage slideshow shows docs/showcase/*.baf, so each must be formatted
# and work with this compiler.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

enter_project
for file in "$REPO_DIR"/docs/showcase/*.baf; do
    name="$(basename "$file" .baf)"
    "$BAF_BIN" fmt --check "$file"
    if grep -q '^import "testing"\|^	"testing"' "$file"; then
        mkdir "$name"
        cp "$file" "$name/showcase.test.baf"
        "$BAF_BIN" test "$name"
    else
        "$BAF_BIN" check "$file"
    fi
done
