#!/usr/bin/env bash
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

cd "$tmp_dir"
"$BAF_BIN" new main

if ! cmp -s main/baf.toml <(printf 'name = "main"\n') ||
    ! cmp -s main/main.baf <(printf 'import "fmt"\n\nfn main() void {\n\tfmt.println("Hello, world!")\n}\n'); then
    echo "FAIL new project contents"
    exit 1
fi

"$BAF_BIN" fmt --check main
if [[ "$(cd main && "$BAF_BIN" run)" != 'Hello, world!' ]]; then
    echo "FAIL new project should run without edits"
    exit 1
fi
if [[ "$(cd main && "$BAF_BIN" build && ./main)" != 'Hello, world!' ]]; then
    echo "FAIL new project should build without edits"
    exit 1
fi

printf 'existing source\n' > main/main.baf
mkdir empty
touch file
ln -s main linked
for name in main empty file linked; do
    if diag="$("$BAF_BIN" new "$name" 2>&1)" || [[ "$diag" != *"already exists"* ]]; then
        echo "FAIL new should refuse existing path '$name': $diag"
        exit 1
    fi
done
if [[ "$(cat main/main.baf)" != 'existing source' || "$(cat main/baf.toml)" != 'name = "main"' ||
    -n "$(ls -A empty)" || ! -L linked ]]; then
    echo "FAIL new should preserve existing paths"
    exit 1
fi

for name in '' '.' 'nested/child' 'bad name' '-bad' 'fmt' 'baf.toml' 'main.baf'; do
    if diag="$("$BAF_BIN" new "$name" 2>&1)" || [[ -z "$diag" ]]; then
        echo "FAIL new should reject invalid name '$name': $diag"
        exit 1
    fi
done
if "$BAF_BIN" new 2>/dev/null || "$BAF_BIN" new extra argument 2>/dev/null ||
    [[ -e extra || -e nested || -e fmt || -e baf.toml || -e main.baf ]]; then
    echo "FAIL invalid new arguments should not create projects"
    exit 1
fi

echo "PASS new project creation and argument validation"
