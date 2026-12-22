#!/usr/bin/env bash
set -euo pipefail

# Usage: run_errors.sh [BAF_BIN [CASE...]]
#
# Checks each .baf file under tests/errors (or each CASE given) with
# `baf check` and compares its errors with the file's annotations. A line
# that should fail to compile ends with
#
#     // error: <text>
#
# and passes when the compiler reports an error on that line whose message
# contains <text>. A line that reports several errors repeats the comment:
# `// error: <a> // error: <b>`. An error the compiler reports in another
# file, such as an imported package, is expected by a line of its own:
#
#     // error elsewhere: <text>
#
# Every annotation must be matched and every reported error must be
# annotated, so a case cannot pass by failing for another reason. Files
# under tests/errors/lib are packages that cases import, not cases. Cases
# import them as "errors_test/lib/<name>".
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BAF_BIN="$(realpath "${1:-$SCRIPT_DIR/../build/compiler/baf}")"
shift || true
if [[ ! -x "$BAF_BIN" ]]; then
    echo "run_errors.sh: compiler not found at $BAF_BIN; build it or pass its path as the first argument" >&2
    exit 2
fi
export BAF_STD_DIR="${BAF_STD_DIR:-$SCRIPT_DIR/../std}"

ERRORS_DIR="$SCRIPT_DIR/errors"
# The manifest in tests/errors names the project, and baf looks for it from
# the working directory.
cd "$ERRORS_DIR"

if [[ $# -gt 0 ]]; then
    cases=()
    for arg; do cases+=("$(realpath --relative-to=. "$OLDPWD/$arg" 2>/dev/null || realpath --relative-to=. "$arg")"); done
else
    mapfile -t cases < <(find . -path ./lib -prune -o -name '*.baf' -print | sed 's#^\./##' | sort)
fi

diag_re='^(.+):([0-9]+):[0-9]+: error: (.*)$'
marker='// error: '
elsewhere_re='^[[:space:]]*// error elsewhere: (.*[^[:space:]])[[:space:]]*$'

passed=0
failed=0
for file in "${cases[@]}"; do
    abs="$PWD/$file"
    # Expected errors, as "<line>|<text>"; line 0 is another file.
    want=()
    line_no=0
    while IFS= read -r line || [[ -n "$line" ]]; do
        line_no=$((line_no + 1))
        if [[ "$line" =~ $elsewhere_re ]]; then
            want+=("0|${BASH_REMATCH[1]}")
        elif [[ "$line" == *"$marker"* ]]; then
            rest="${line#*"$marker"}"
            while [[ "$rest" == *" $marker"* ]]; do
                text="${rest%% "$marker"*}"
                want+=("$line_no|${text%"${text##*[![:space:]]}"}")
                rest="${rest#*" $marker"}"
            done
            want+=("$line_no|${rest%"${rest##*[![:space:]]}"}")
        fi
    done < "$file"

    problems=()
    if [[ ${#want[@]} -eq 0 ]]; then
        problems+=("has no '// error:' annotation")
    fi

    status=0
    diag="$("$BAF_BIN" check "$file" 2>&1)" || status=$?
    if [[ $status -eq 0 ]]; then
        problems+=("was accepted")
    fi

    matched=()
    while IFS= read -r d; do
        [[ -z "$d" ]] && continue
        if [[ "$d" =~ $diag_re ]]; then
            path="${BASH_REMATCH[1]}"
            l="${BASH_REMATCH[2]}"
            msg="${BASH_REMATCH[3]}"
            [[ "$path" == "$abs" || "$path" == "$file" ]] || l=0
            hit=0
            for i in "${!want[@]}"; do
                if [[ "${want[$i]%%|*}" == "$l" && "$msg" == *"${want[$i]#*|}"* ]]; then
                    matched[$i]=1
                    hit=1
                fi
            done
            if [[ $hit -eq 0 ]]; then
                if [[ $l -eq 0 ]]; then
                    problems+=("unexpected error in $path:${BASH_REMATCH[2]}: $msg")
                else
                    problems+=("unexpected error at line $l: $msg")
                fi
            fi
        elif [[ "$d" == *"error: "* ]]; then
            problems+=("unexpected error: $d")
        fi
    done <<< "$diag"
    for i in "${!want[@]}"; do
        if [[ -z "${matched[$i]+x}" ]]; then
            l="${want[$i]%%|*}"
            [[ $l -eq 0 ]] && l="elsewhere" || l="line $l"
            problems+=("missing error at $l: ${want[$i]#*|}")
        fi
    done

    if [[ ${#problems[@]} -eq 0 ]]; then
        passed=$((passed + 1))
    else
        failed=$((failed + 1))
        echo "FAIL $file"
        printf '    %s\n' "${problems[@]}"
        if [[ -n "$diag" ]]; then
            echo "    compiler output:"
            printf '%s\n' "$diag" | sed 's/^/        /'
        fi
    fi
done

echo "$passed passed, $failed failed"
[[ $failed -eq 0 ]]
