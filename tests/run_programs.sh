#!/usr/bin/env bash
set -euo pipefail

# Usage: run_programs.sh [BAF_BIN [PROGRAM...]]
#
# Runs each program under tests/e2e that has a golden output file, in debug
# and optimized builds, and compares what it prints with that file:
#
#   foo.baf, or a package directory foo/   ->  foo.out
#   output that differs between profiles   ->  foo.debug.out, foo.optimized.out
#
# A program must exit 0, and its standard output must match. A comment line
# in the program (the directory's main.baf for a package) changes how it runs:
#
#   // e2e: unordered    compare the lines after sorting them
#   // e2e: cpus <n>     skip the program on a machine with fewer CPUs
#
# PROGRAM may name a .baf file, a package directory or a .out file.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BAF_BIN="$(realpath "${1:-$SCRIPT_DIR/../build/compiler/baf}")"
shift || true
if [[ ! -x "$BAF_BIN" ]]; then
    echo "run_programs.sh: compiler not found at $BAF_BIN; build it or pass its path as the first argument" >&2
    exit 2
fi
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
export BAF_STD_DIR="${BAF_STD_DIR:-$REPO_DIR/std}"

# Programs run from the repository root: the root baf.toml names the project,
# and source locations in their output start with its name, baf/.
programs=()
if [[ $# -gt 0 ]]; then
    for arg; do
        p="$(realpath --relative-to="$REPO_DIR" "$arg")"
        p="${p%.out}"
        p="${p%.debug}"
        p="${p%.optimized}"
        programs+=("${p%.baf}")
    done
fi
cd "$REPO_DIR"
if [[ ${#programs[@]} -eq 0 ]]; then
    mapfile -t programs < <(find tests/e2e -name '*.out' | sed -E 's/(\.debug|\.optimized)?\.out$//' | sort -u)
fi

stderr_file="$(mktemp)"
trap 'rm -f "$stderr_file"' EXIT
cpus="$(nproc)"
passed=0
failed=0
skipped=0
for program in "${programs[@]}"; do
    if [[ -f "$program.baf" ]]; then
        target="$program.baf"
        source="$target"
    elif [[ -d "$program" ]]; then
        target="$program"
        source="$program/main.baf"
    else
        echo "FAIL $program: no program named $program.baf or $program/"
        failed=$((failed + 1))
        continue
    fi

    unordered=0
    needed_cpus=1
    while IFS= read -r directive; do
        case "$directive" in
            unordered*) unordered=1 ;;
            cpus\ *) needed_cpus="${directive#cpus }"; needed_cpus="${needed_cpus%% *}" ;;
            *) echo "FAIL $program: unknown directive '// e2e: $directive'"; failed=$((failed + 1)); continue 2 ;;
        esac
    done < <(sed -n 's#^// e2e: ##p' "$source")
    if (( cpus < needed_cpus )); then
        echo "SKIP $program: needs $needed_cpus CPUs"
        skipped=$((skipped + 1))
        continue
    fi

    for profile in debug optimized; do
        golden="$program.$profile.out"
        [[ -f "$golden" ]] || golden="$program.out"
        if [[ ! -f "$golden" ]]; then
            echo "FAIL ($profile) $program: no $program.out or $program.$profile.out"
            failed=$((failed + 1))
            continue
        fi

        status=0
        out="$("$BAF_BIN" run "$target" "--$profile" 2>"$stderr_file")" || status=$?
        want="$(< "$golden")"
        if [[ $unordered -eq 1 ]]; then
            out="$(LC_ALL=C sort <<< "$out")"
            want="$(LC_ALL=C sort <<< "$want")"
        fi
        if [[ $status -ne 0 || "$out" != "$want" ]]; then
            failed=$((failed + 1))
            echo "FAIL ($profile) $target (exit status $status)"
            diff -u --label "$golden" --label "$target output" <(printf '%s\n' "$want") <(printf '%s\n' "$out") | sed 's/^/    /' || true
            if [[ -s "$stderr_file" ]]; then
                echo "    stderr:"
                sed 's/^/        /' "$stderr_file"
            fi
        else
            passed=$((passed + 1))
        fi
    done
done
echo "$passed passed, $failed failed, $skipped skipped"
[[ $failed -eq 0 ]]
