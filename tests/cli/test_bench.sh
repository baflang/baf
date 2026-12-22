#!/usr/bin/env bash
# baf test and baf bench: discovery, failing tests, benchmark signatures and allocation counts.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

for mode in "debug" "optimized"; do
    flag=""
    if [[ "$mode" == "optimized" ]]; then
        flag="--optimized"
    fi
    if [[ -n "$flag" ]]; then
        test_out="$("$BAF_BIN" test "$E2E_DIR/calc_pkg" "$flag")"
    else
        test_out="$("$BAF_BIN" test "$E2E_DIR/calc_pkg")"
    fi
    if [[ "$test_out" != $'2 passed, 0 failed' ]]; then
        echo "FAIL ($mode) baf test calc_pkg:"
        printf '%s\n' "$test_out"
        exit 1
    fi
    echo "PASS ($mode) baf test calc_pkg"

    # std/task imports sync, so the tests of sync, which use tasks, live outside its package
    if ! sync_test_out="$("$BAF_BIN" test "$E2E_DIR/sync_pkg" ${flag:+"$flag"})" ||
       [[ ! "${sync_test_out##*$'\n'}" =~ ^[1-9][0-9]*\ passed,\ 0\ failed$ ]]; then
        echo "FAIL ($mode) baf test sync_pkg:"
        echo "$sync_test_out"
        exit 1
    fi
    echo "PASS ($mode) baf test sync_pkg"
done

bench_out="$("$BAF_BIN" bench "$STD_DIR/encoding/json")"
mapfile -t bench_results <<< "$bench_out"
if [[ "${#bench_results[@]}" -ne 6 ]]; then
    echo "FAIL baf bench std/encoding/json produced unexpected output:"
    printf '%s\n' "$bench_out"
    exit 1
fi
for name in {ser,deser}_{skinny,wide,nested}; do
    pattern="^${name} +[0-9]+\.[0-9]+ ns/op +[0-9]+\.[0-9]+ B/op +[0-9]+\.[0-9]+ allocs/op$"
    if ! grep -Eq "$pattern" <<< "$bench_out"; then
        echo "FAIL baf bench std/encoding/json is missing a result for $name:"
        printf '%s\n' "$bench_out"
        exit 1
    fi
done
echo "PASS baf bench std/encoding/json"

enter_project

suite_dir="$tmp_dir/suite"
mkdir -p "$suite_dir/group/child" "$suite_dir/.baf/deps" "$suite_dir/nested" "$suite_dir/other-target" "$suite_dir/bench-only"
for scope in root child; do
    package_dir="$suite_dir"
    if [[ "$scope" == "child" ]]; then
        package_dir="$suite_dir/group/child"
    fi
    cat > "$package_dir/suite.test.baf" <<EOF
import "bench"
fn test_${scope}_suite() void {}
fn bench_${scope}_suite(b *bench.B) void {}
EOF
done
printf 'fn helper() void {}\n' > "$suite_dir/source.baf"
cat > "$suite_dir/dedicated.bench.baf" <<'EOF'
import "bench"
fn bench_dedicated(b *bench.B) void { helper() }
fn test_benchmark_helper() void { panic("benchmark helper is not a test") }
EOF
cat > "$suite_dir/bench-only/only.linux.bench.baf" <<'EOF'
import "bench"
fn bench_only(b *bench.B) void {}
EOF
printf 'name = "nested"\n' > "$suite_dir/nested/baf.toml"
printf 'invalid source\n' > "$suite_dir/nested/ignored.test.baf"
printf 'invalid source\n' > "$suite_dir/.baf/deps/ignored.test.baf"
printf 'invalid source\n' > "$suite_dir/other-target/ignored.darwin.test.baf"
printf 'invalid source\n' > "$suite_dir/other-target/ignored.darwin.bench.baf"
ln -s group/child "$suite_dir/linked-child"
mkdir "$suite_dir/tests-only"
printf 'fn test_tests_only() void {}\n' > "$suite_dir/tests-only/only.test.baf"

test_out="$(cd "$suite_dir" && "$BAF_BIN" test)"
bench_out="$(cd "$suite_dir" && "$BAF_BIN" bench)"
if [[ "$test_out" != $'3 passed, 0 failed' ||
      "$bench_out" != *"root_suite "* || "$bench_out" != *"child_suite "* ||
      "$bench_out" != *"dedicated "* || "$bench_out" != *"only "* ||
      "$bench_out" == *"linked-child"* || "$bench_out" == *"tests-only"* ||
      "$bench_out" == *"No benchmarks found"* ]]; then
    printf 'FAIL recursive discovery from the working directory\n%s\n%s\n' "$test_out" "$bench_out"
    exit 1
fi

test_out="$("$BAF_BIN" test "$suite_dir/group")"
bench_out="$("$BAF_BIN" bench "$suite_dir/group")"
if [[ "$test_out" != $'1 passed, 0 failed' ||
      "$bench_out" != *"child_suite "* || "$bench_out" == *"root_suite "* ]]; then
    printf 'FAIL recursive discovery from a directory argument\n%s\n%s\n' "$test_out" "$bench_out"
    exit 1
fi

test_out="$("$BAF_BIN" test "$suite_dir/suite.test.baf")"
if [[ "$test_out" != $'1 passed, 0 failed' ]]; then
    printf 'FAIL test discovery for an explicit file\n%s\n' "$test_out"
    exit 1
fi
bench_out="$("$BAF_BIN" bench "$suite_dir/dedicated.bench.baf")"
if [[ "$bench_out" != "dedicated "* || "$bench_out" == *"root_suite "* ]]; then
    printf 'FAIL benchmark discovery for an explicit file\n%s\n' "$bench_out"
    exit 1
fi
printf '{}' | "$BAF_BIN" check "$suite_dir/dedicated.bench.baf" --overlay --report-escapes

test_out="$("$BAF_BIN" test "$suite_dir" --no-recursive)"
bench_out="$("$BAF_BIN" bench "$suite_dir" --no-recursive)"
if [[ "$test_out" != $'1 passed, 0 failed' ||
      "$bench_out" != *"root_suite "* || "$bench_out" != *"dedicated "* ||
      "$bench_out" == *"child_suite "* || "$bench_out" == *"only "* ]]; then
    printf 'FAIL package-only suite discovery\n%s\n%s\n' "$test_out" "$bench_out"
    exit 1
fi

printf 'invalid source\n' > "$suite_dir/broken.bench.baf"
"$BAF_BIN" check "$suite_dir"
test_out="$("$BAF_BIN" test "$suite_dir" --no-recursive)"
if [[ "$test_out" != $'1 passed, 0 failed' ]]; then
    printf 'FAIL test suite should exclude benchmark files\n%s\n' "$test_out"
    exit 1
fi

printf 'invalid source\n' > "$suite_dir/broken.test.baf"
mkdir "$suite_dir/aborted"
printf 'fn test_aborted() void { panic("test aborted") }\n' > "$suite_dir/aborted/aborted.test.baf"
expected_test_out="✗ $suite_dir
✗ $suite_dir/aborted
2 passed, 0 failed, 2 packages failed"
if test_out="$("$BAF_BIN" test "$suite_dir" 2> "$tmp_dir/suite_stderr")" ||
    [[ "$test_out" != "$expected_test_out" ||
       "$(< "$tmp_dir/suite_stderr")" != *"broken.test.baf"*"panic: test aborted"* ]]; then
    printf 'FAIL recursive test should report package failures and continue\n%s\n' "$test_out"
    cat "$tmp_dir/suite_stderr"
    exit 1
fi
echo "PASS recursive test and benchmark discovery"

# Verify the old suffix is ordinary source and the new suffix runs a failing test.
mkdir -p "$tmp_dir/fail_pkg"
cat > "$tmp_dir/fail_pkg/fail_test.baf" <<'EOF'
import "testing"
fn test_fail(t *testing.T) void {
    t.assert(1 == 2, "math is broken")
}
EOF
test_out="$("$BAF_BIN" test "$tmp_dir/fail_pkg")"
if [[ "$test_out" != "0 passed, 0 failed" ]]; then
    echo "FAIL _test.baf was discovered as a test file: $test_out"
    exit 1
fi
mv "$tmp_dir/fail_pkg/fail_test.baf" "$tmp_dir/fail_pkg/fail.test.baf"
mkdir "$tmp_dir/fail_pkg/child"
printf 'fn test_pass() void {}\n' > "$tmp_dir/fail_pkg/child/pass.test.baf"
if test_out="$("$BAF_BIN" test "$tmp_dir/fail_pkg" 2> "$tmp_dir/test_stderr")" ||
    [[ "$test_out" != $'✗ fail\n1 passed, 1 failed' ||
       "$(< "$tmp_dir/test_stderr")" != *"math is broken"* ]]; then
    echo "FAIL .test.baf did not run the failing test: $test_out"
    exit 1
fi
echo "PASS failing baf test exits non-zero"

mkdir -p "$tmp_dir/bench_pkg"
cat > "$tmp_dir/bench_pkg/invalid_bench.baf" <<'EOF'
fn bench_invalid() void {}
EOF
bench_out="$("$BAF_BIN" bench "$tmp_dir/bench_pkg" --debug)"
if [[ "$bench_out" != "No benchmarks found" ]]; then
    echo "FAIL ordinary .baf file was discovered as a benchmark file: $bench_out"
    exit 1
fi
mv "$tmp_dir/bench_pkg/invalid_bench.baf" "$tmp_dir/bench_pkg/invalid.test.baf"
if bench_out="$("$BAF_BIN" bench "$tmp_dir/bench_pkg/invalid.test.baf" --debug 2>&1)" ||
    [[ "$bench_out" != *"benchmark function 'bench_invalid' must have signature 'fn bench_invalid(b *bench.B) void'"* ]]; then
    echo "FAIL invalid benchmark signature was not diagnosed: $bench_out"
    exit 1
fi
echo "PASS benchmark discovery and signature validation"

cat > "$tmp_dir/bench_pkg/allocs.bench.baf" <<'EOF'
import "bench"

extern fn baf_gc_collect() void

fn bench_allocs(b *bench.B) void {
    _ = make([]u8, 128)
    b.reset_timer()
    for i := 0; i < b.n; i++ {
        _ = make([]u8, 16)
    }
    baf_gc_collect()
}
EOF
bench_out="$("$BAF_BIN" bench "$tmp_dir/bench_pkg/allocs.bench.baf")"
if [[ "$bench_out" != "allocs "*" ns/op "*" 16.00 B/op "*" 1.00 allocs/op" ]]; then
    echo "FAIL benchmark allocation totals after reset and collection: $bench_out"
    exit 1
fi
echo "PASS benchmark allocation totals"
