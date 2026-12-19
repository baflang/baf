#!/usr/bin/env bash
set -euo pipefail

# Usage: run_e2e.sh [BAF_BIN [E2E_DIR]]
# Defaults to build/compiler/baf and tests/e2e in this checkout.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BAF_BIN="$(realpath "${1:-$SCRIPT_DIR/../build/compiler/baf}")"
if [[ $# -ge 3 ]]; then
    E2E_DIR="$3"
else
    E2E_DIR="${2:-$SCRIPT_DIR/e2e}"
fi
if [[ ! -x "$BAF_BIN" ]]; then
    echo "run_e2e.sh: compiler not found at $BAF_BIN; build it or pass its path as the first argument" >&2
    exit 2
fi
E2E_DIR="$(cd "$E2E_DIR" && pwd)"
cd "$E2E_DIR/../.."
STD_DIR="$PWD/std"

export BAF_STD_DIR="$STD_DIR"

run_case() {
    local file="$1"
    local expected="$2"
    local profile_flag="${3:-}"
    local label="${4:-debug}"

    local out
    if [[ -n "$profile_flag" ]]; then
        out="$("$BAF_BIN" run "$file" "$profile_flag")"
    else
        out="$("$BAF_BIN" run "$file")"
    fi

    if [[ "${5:-}" == "unordered" ]]; then
        out="$(LC_ALL=C sort <<< "$out")"
        expected="$(LC_ALL=C sort <<< "$expected")"
    fi
    if [[ "$out" != "$expected" ]]; then
        echo "FAIL ($label) $file:"
        echo "--- expected ---"
        printf '%s\n' "$expected"
        echo "--- got ---"
        printf '%s\n' "$out"
        exit 1
    fi
    echo "PASS ($label) $(basename "$file")"
}

ARITH_EXPECTED=$'16\n3\n19\n0\n255\n127.5\nhello baf\n9\ntrue'
FIB_EXPECTED=$'55\n55\n16'
GC_EXPECTED=$'10\n45'
NESTED_EXPECTED=$'2\n777'
IMPORTS_EXPECTED=$'imports ok\n15\n7'
ARRAYS_EXPECTED=$'copy=0,2,3,1 b0=9 len=4\npass=1006 after=0\ngrid=7,8 dims=3,6\npoints=2,3,0,6\nglobals=9,16\nrange=135,100\nslice=50,60,2 cap=3\nhalves=33,44,55\nlarge=44,33630,33674,true\nrecords=4,19,head\nclosure=12\ndeferred=1,12\nmap=44,false\nany=4,true\ngeneric=2.5,1\niface=497\nhuge=0,1,9\ndone'
SLICES_EXPECTED=$'5\ncap ok\n16\n7\n20\n40\n0'
MAPS_EXPECTED=$'3\ntrue\n15\nfalse\n0\n65\n2\n8\n7\n222\n1\n13\n-7\n0\n1'
ESCAPE_EXPECTED=$'42\n99\n60\n0'
PRINTF_EXPECTED=$'hello, baf\nslice=bcd|\nsigned=-12,-345,-67890,-1234567890123\nunsigned=250,65500,4000000000,18446744073709551615\nlit_u=42\nhex=ff,FF,002a\nfloat=1.500000,3.14,2.5\nbool=true,false\nv=-7,18446744073709551615,2.5,true,bcd\npct=100%,zero\npad=[    hi][hi    ][hel]\ndyn=ok,99'
PRINTF_EXPECTED+=$'\nsprintf=[bcd  ] 002a 3.14 false 18446744073709551615\nsprintf=100%\nsprintf_empty=true,sprintf_bytes=true\nkept=still here,0000000042'
SYS_IO_EXPECTED=$'raw sys\npure baf'
CLOSURES_EXPECTED=$'double=12\nnil=true,true\ncnt=15,17,101\nnest=34,35\niife=47\nfield=15\nop=42\nop2=42\ncurry=35\nblk=14\nbm=8,8,5,8\nkept=777\nlive=0'
MULTI_RETURN_EXPECTED=$'div=3,2\nfwd=4,5\nredecl=4,3\nswap=20,10\npipe=7,1\nclos=49,51\ngc=42,ok\nlive=0\nok=10,true'
DEFER_SWITCH_EXPECTED=$'clos:last\nloop:2\nloop:1\nloop:0\nd2:20\nd1:10\nreturning\nholder=123\nlive=0\nsw_num=zero,small,other\nsw_str=1,2,9\nsw_tagless=neg,zero,pos\nloop_sw=417\nsw_wide_short=0,1,3,8,-1\nsw_wide_long=0,9,16,17,-1\nsw_comptime=11,33,-1'
GENERICS_EXPECTED=$'id=42,hello\nswap=abc,123\nbox=15,45\nbox_recv=4\nnested=88\npair=yes,true\nmap_slice=4,2,8\nfnval=99\nset=true,false\nnode=2,2\nlive=0'
INFERRED_STRUCT_LIT_EXPECTED=$'slice=3,3,4,0\narray=2,2,0\nnested_slices=2,6\nmap=3,9\nnested=2,3,l1,5,0\ncall=3,30\nmethod=3,4\nvariadic=7\npkg=22\nreturn=0,2\ntuple=15,true,true\nassign=7,0,9,100,11\ngeneric_struct=7\ngeneric_call=100,8\ngeneric_fixed=42\nappend=6,1\nglobals=0,4,3,5\nclosure=42'
VARIADIC_EXPECTED=$'sum=0,1,6\nspread=15\njoin=[a, b, c],[]\nany=3,0\nnil=true,false\ngeneric=7,y,4\nmethod=48\nvalues=3,15,103\nshared=99\nappend=10,5,4,7,abcd\nappend_gc=w0,w49\nlog:n=42,true,1.5,200,-3,<Point>,<nil>\nsprintf=a/ff,%d\ngc=321\nlive=0'
SOURCE_LOCATION_EXPECTED=$'here=baf/tests/e2e/source_location.baf:49:15:main\ndirect=baf/tests/e2e/source_location.baf:50:2:main\nchain=baf/tests/e2e/source_location.baf:51:2:main\nvalue=baf/tests/e2e/source_location.baf:52:7:main\nlog_method=baf/tests/e2e/source_location.baf:56:2:main\nlog_bound=baf/tests/e2e/source_location.baf:57:7:main\nlog_iface=baf/tests/e2e/source_location.baf:26:1:Logger.info\ngeneric=baf/tests/e2e/source_location.baf:61:2:main\ngeneric=baf/tests/e2e/source_location.baf:62:2:main\ndefer=baf/tests/e2e/source_location.baf:40:8:deferred\ntracked_defer=baf/tests/e2e/source_location.baf:64:2:main\nclosure=baf/tests/e2e/source_location.baf:66:3:main'
GENERICS_PKG_EXPECTED=$'xpkg=21,42'
INTERFACES_EXPECTED=$'shapes=rect:12,circle:12,sum=24\nmapper=14,18\nwiden=3,abc,0,eof\nnil_widen=true,true\nbefore_close\nclosed:res1\nafter_close=true\ngc_kept=555,4,keep\nlive=0'
DYNAMIC_INTERFACES_EXPECTED=$'widen=40,4,true,7,true\nany=true,bad,true,true\nunbox=WOOF rex,cat tom,WOOF rex,true,false,false,bad,true,false,true\nkind=nil|i64 42|str-or-bool true|str-or-bool true|WOOF rex|named tom|big|error EOF|other\nnarrow=dog,someone,nobody,42\ngeneric=true,true,false\ncaptured=2,rex,kit'
STRUCT_LIT_ADDR_EXPECTED=$'pair=10,1,2,true\nlist=50,item-49,item-47\nnested=outer,inneritem-3,2\nmade=5,made global=7,global items=3,4\nabc/abd=truetruefalsefalsefalsetrue\nabd/abc=falsefalsetruetruefalsetrue\nabc/abc=falsetruefalsetruetruefalse\nab/abc=truetruefalsefalsefalsetrue\nempty=truetruefalsefalsefalsetrue,falsetruefalsetruetruefalse\nhigh=falsefalsetruetruefalsetrue\nslices=truetruefalsefalsefalsetrue,truetruefalsefalsefalsetrue\nsorted=alpha<zeta'
STRINGS_BYTES_EXPECTED=$'chars=97,65,nl,sq,A\nconv=Xi!,hi!,hO!\nconcat=baf-lang,f-la\ncopy=3,1,2,3,4,hell\nlive=0'
COMPTIME_ATTRS_EXPECTED=$'table=accounts,none\nbad=true,out of range: id\ngood=true\njson=true,{"account_id":42}\ndec=true,777,neo,\nkept={"account_id":123,"nick":"kept"}\nlive=0'
TRY_OR_EXPECTED=$'res=14,true,true,neg,custom-err\npair=10,pair\nor_expr=8,77,1\nmap=0,2,99\nif_or=yes\nvoid=true,true,true,true,151\nopt_none=true,opt=99,false\nptr_or=12,34,88,true,55,1\nloop=12\npanic_ok=12\ncap=custom-err\ngc_res=55\nlive=0'
VOID_SYMMETRY_EXPECTED=$'t1:void\nt2:val\niface:ok\nn=77,m=99,len_m=1,log=10:one,body,deferred'
GC_OPT_DEBUG_EXPECTED=$'42\n1\n1\n1\n1\n23\n1\n41\n4\n10\n20\n2\n7\n6\n2\n12\n2\n10\n20'
GC_OPT_EXPECTED=$'42\n0\n0\n0\n0\n23\n0\n41\n0\n10\n20\n1\n7\n6\n0\n12\n0\n10\n20'
SPAWN_OUTPUT_EXPECTED="$(
    for ((worker = 0; worker < 8; worker++)); do
        for ((row = 0; row < 20; row++)); do
            printf 'worker %d row %02d: done\nprint ok\nprintln ok\n' "$worker" "$row"
        done
    done
)"

for mode in "debug" "optimized"; do
    flag=""
    if [[ "$mode" == "optimized" ]]; then
        flag="--optimized"
    fi
    run_case "$E2E_DIR/arithmetic.baf" "$ARITH_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/fibonacci.baf" "$FIB_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/structs_and_gc.baf" "$GC_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/nested_struct_gc.baf" "$NESTED_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/imports_pkg/main.baf" "$IMPORTS_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/inferred_struct_lit/main.baf" "$INFERRED_STRUCT_LIT_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/slices.baf" "$SLICES_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/arrays.baf" "$ARRAYS_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/maps.baf" "$MAPS_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/any.baf" "any ok" "$flag" "$mode"
    run_case "$E2E_DIR/escape_analysis.baf" "$ESCAPE_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/printf.baf" "$PRINTF_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/sys_io.baf" "$SYS_IO_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/closures.baf" "$CLOSURES_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/multi_return.baf" "$MULTI_RETURN_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/defer_switch.baf" "$DEFER_SWITCH_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/spawn" "spawn ok" "$flag" "$mode"
    run_case "$E2E_DIR/spawn_output.baf" "$SPAWN_OUTPUT_EXPECTED" "$flag" "$mode" "unordered"
    run_case "$E2E_DIR/generics.baf" "$GENERICS_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/generics_pkg/main.baf" "$GENERICS_PKG_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/variadic.baf" "$VARIADIC_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/interfaces.baf" "$INTERFACES_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/dynamic_interfaces.baf" "$DYNAMIC_INTERFACES_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/strings_bytes.baf" "$STRINGS_BYTES_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/struct_lit_addr_string_order.baf" "$STRUCT_LIT_ADDR_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/comptime_attrs.baf" "$COMPTIME_ATTRS_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/panic_error.baf" "e1=true,e2=custom-7,e3=boom,fn=42,even=8" "$flag" "$mode"
    run_case "$E2E_DIR/try_or.baf" "$TRY_OR_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/source_location.baf" "$SOURCE_LOCATION_EXPECTED" "$flag" "$mode"
    # Each panic names the line it happened on, or the caller of a tracked function.
    while IFS='|' read -r kind message position; do
        panic_err="$("$BAF_BIN" run "$E2E_DIR/panic_location.baf" ${flag:+"$flag"} -- "$kind" 2>&1 >/dev/null || true)"
        panic_want="panic: $message"$'\n'"    at baf/tests/e2e/panic_location.baf:$position in main"
        if [[ "$panic_err" != "$panic_want" ]]; then
            echo "FAIL ($mode) panic location for $kind:"
            printf -- '--- expected ---\n%s\n--- got ---\n%s\n' "$panic_want" "$panic_err"
            exit 1
        fi
    done <<'PANICS'
index|index out of range [3] with length 3|37:7
slice|slice bounds out of range [2:1] with capacity/length 3|39:7
nil|nil pointer dereference|41:7
div|integer divide by zero|43:7
shift|negative shift amount|45:7
iface|call on nil interface|47:7
str|boom|49:3
int|42|51:3
error|bad thing|53:3
tracked|check failed|55:3
deferred|late|57:9
PANICS
    echo "PASS ($mode) panic_location.baf"
    # Each panic prints the frames below the one it names. Standard library frames
    # (the task runner) are left out of the comparison.
    while IFS='|' read -r kind message frames; do
        trace_err="$("$BAF_BIN" run "$E2E_DIR/panic_trace.baf" ${flag:+"$flag"} -- "$kind" 2>&1 >/dev/null || true)"
        trace_err="$(grep -v '^    at task/' <<< "$trace_err")"
        trace_want="panic: $message"
        IFS=',' read -ra trace_frames <<< "$frames"
        for frame in "${trace_frames[@]}"; do
            trace_want+=$'\n'"    at baf/tests/e2e/panic_trace.baf:$frame"
        done
        if [[ "$trace_err" != "$trace_want" ]]; then
            echo "FAIL ($mode) panic trace for $kind:"
            printf -- '--- expected ---\n%s\n--- got ---\n%s\n' "$trace_want" "$trace_err"
            exit 1
        fi
    done <<'TRACES'
method|index out of range [-1] with length 0|14:9 in Stack.top,20:10 in depth,22:10 in depth,22:10 in depth,36:10 in run,55:6 in main
closure|index out of range [-1] with length 0|14:9 in Stack.top,20:10 in depth,22:10 in depth,39:27 in run.func2,38:31 in run.func1,39:10 in run,55:6 in main
tracked|must failed|41:3 in run,55:6 in main
task|index out of range [-1] with length 0|14:9 in Stack.top,20:10 in depth,45:9 in run.func1
TRACES
    echo "PASS ($mode) panic_trace.baf"
    run_case "$E2E_DIR/void_symmetry.baf" "$VOID_SYMMETRY_EXPECTED" "$flag" "$mode"
    run_case "$E2E_DIR/task_stack_growth.baf" "168226 704679 314033 142099 24168192" "$flag" "$mode"
    overflow_err="$("$BAF_BIN" run "$E2E_DIR/task_stack_growth.baf" ${flag:+"$flag"} -- overflow 2>&1 >/dev/null || true)"
    overflow_frames="$(grep -c '^    at baf/tests/e2e/task_stack_growth.baf:[0-9:]* in forever$' <<< "$overflow_err" || true)"
    if [[ "$(head -1 <<< "$overflow_err")" != "panic: stack overflow (task stack limit is 64 MiB)" ||
          "$overflow_err" != *$'\n    ... '*' frames elided ...'$'\n'* ||
          "$overflow_err" != *'in main.func1'* || "$overflow_frames" -lt 100 ]]; then
        echo "FAIL ($mode) task_stack_growth.baf overflow:"
        printf '%s\n' "$overflow_err"
        exit 1
    fi
    main_overflow_err="$("$BAF_BIN" run "$E2E_DIR/main_stack_overflow.baf" ${flag:+"$flag"} 2>&1 >/dev/null || true)"
    if [[ "$(head -1 <<< "$main_overflow_err")" != "panic: stack overflow in main (limit set by ulimit -s)" ||
          "$main_overflow_err" != *'main_stack_overflow.baf'*' in forever'* ]]; then
        echo "FAIL ($mode) main_stack_overflow.baf:"
        printf '%s\n' "$main_overflow_err"
        exit 1
    fi
    echo "PASS ($mode) main_stack_overflow.baf"
    run_case "$E2E_DIR/task_stack_segments.baf" "67961066 0.003428571 0.003428571" "$flag" "$mode"
    run_case "$E2E_DIR/atomic.baf" "atomic ok" "$flag" "$mode"
    run_case "$E2E_DIR/hints.baf" "total=200 twice=6 value=42 pick=2" "$flag" "$mode"
    run_case "$E2E_DIR/gc_sync_stress.baf" "stress_ok=true,mu=1200,rw=600,once=1" "$flag" "$mode"
    run_case "$E2E_DIR/gc_large_heap.baf" "large_heap_ok" "$flag" "$mode"
    run_case "$E2E_DIR/gc_footprint.baf" "footprint ok=true 9999 7" "$flag" "$mode"
    run_case "$E2E_DIR/gc_globals.baf" "0 corrupted" "$flag" "$mode"
    run_case "$E2E_DIR/global_init.baf" "global_init ok" "$flag" "$mode"
    run_case "$E2E_DIR/const_shadowing/main.baf" "const_shadowing ok" "$flag" "$mode"
    if (( $(nproc) > 1 )); then
        run_case "$E2E_DIR/timer_progress.baf" "true" "$flag" "$mode"
    fi
    if [[ "$mode" == "optimized" ]]; then
        run_case "$E2E_DIR/gc_optimization.baf" "$GC_OPT_EXPECTED" "$flag" "$mode"
    else
        run_case "$E2E_DIR/gc_optimization.baf" "$GC_OPT_DEBUG_EXPECTED" "$flag" "$mode"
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

    for std_pkg in errors io bytes strings slices strconv flag bufio math crypto/rand crypto/sha256 crypto/sha512 crypto/chacha20poly1305 encoding/binary encoding/json net net/url net/http atomic task time os os/env os/exec unicode unsafe; do
        if ! std_test_out="$("$BAF_BIN" test "$STD_DIR/$std_pkg" ${flag:+"$flag"})" ||
           [[ ! "${std_test_out##*$'\n'}" =~ ^[1-9][0-9]*\ passed,\ 0\ failed$ ]]; then
            echo "FAIL ($mode) baf test std/$std_pkg:"
            printf '%s\n' "$std_test_out"
            exit 1
        fi
        echo "PASS ($mode) baf test std/$std_pkg"
    done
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

# Verify --emit-ir emits the requested debug profile.
ir_out="$("$BAF_BIN" build "$E2E_DIR/fibonacci.baf" --debug --emit-ir)"
if [[ "$ir_out" != *baf_fn_p[0-9]*_fib_rec* ]]; then
    echo "FAIL --emit-ir did not contain fib_rec"
    exit 1
fi
echo "PASS --emit-ir"

tmp_dir="$(mktemp -d /tmp/baf_neg_XXXXXX)"
trap 'rm -rf "$tmp_dir"' EXIT

install_dir="$tmp_dir/install"
install -Dm755 "$BAF_BIN" "$install_dir/bin/baf"
mkdir -p "$install_dir/share/baf"
cp -R "$STD_DIR" "$install_dir/share/baf/std"
if ! test_out="$(env -u BAF_STD_DIR "$install_dir/bin/baf" test std 2>&1)" ||
    [[ ! "${test_out##*$'\n'}" =~ ^[1-9][0-9]*\ passed,\ 0\ failed$ ]]; then
    printf 'FAIL installed baf test std from its source checkout\n%s\n' "$test_out"
    exit 1
fi
echo "PASS installed baf test std from its source checkout"

# baf build --strip, or [build] strip in the root baf.toml, leaves out debug info,
# and a panic says why there is no trace. --no-strip and baf run keep it.
strip_dir="$tmp_dir/strip"
mkdir -p "$strip_dir"
cp "$E2E_DIR/panic_trace.baf" "$strip_dir/main.baf"
strip_want=$'panic: index out of range [-1] with length 0\n    at strip_demo/main.baf:14:9 in Stack.top'
strip_want+=$'\n    (no stack trace: the program was built without debug info)'
has_debug_info() { readelf -S "$1" | grep -q '\.debug_info'; }
strip_check() {
    local label="$1" bin="$2" stripped="$3"
    if [[ "$stripped" == yes ]]; then
        local err
        err="$("$bin" method 2>&1 >/dev/null || true)"
        if has_debug_info "$bin" || [[ "$err" != "$strip_want" ]]; then
            printf 'FAIL %s should strip debug info:\n%s\n' "$label" "$err"
            exit 1
        fi
    elif ! has_debug_info "$bin"; then
        echo "FAIL $label should keep debug info"
        exit 1
    fi
    echo "PASS $label"
}
printf 'name = "strip_demo"\n' > "$strip_dir/baf.toml"
(cd "$strip_dir" && "$BAF_BIN" build main.baf -o plain && "$BAF_BIN" build main.baf --strip -o flag)
strip_check "baf build keeps debug info" "$strip_dir/plain" no
strip_check "baf build --strip" "$strip_dir/flag" yes
printf 'name = "strip_demo"\n\n[build]\nstrip = true\n' > "$strip_dir/baf.toml"
(cd "$strip_dir" && "$BAF_BIN" build main.baf -o manifest && "$BAF_BIN" build main.baf --no-strip -o kept)
strip_check "[build] strip = true" "$strip_dir/manifest" yes
strip_check "baf build --no-strip overrides [build] strip" "$strip_dir/kept" no
strip_run="$(cd "$strip_dir" && "$BAF_BIN" run main.baf -- method 2>&1 >/dev/null || true)"
if [[ "$strip_run" != *"in main"* ]]; then
    printf 'FAIL baf run ignores [build] strip:\n%s\n' "$strip_run"
    exit 1
fi
echo "PASS baf run ignores [build] strip"
printf 'name = "strip_demo"\n\n[build]\nstrip = "yes"\n' > "$strip_dir/baf.toml"
if strip_err="$(cd "$strip_dir" && "$BAF_BIN" build main.baf -o bad 2>&1)" ||
    [[ "$strip_err" != *"[build] 'strip' must be true or false"* ]]; then
    printf 'FAIL [build] strip must be a boolean:\n%s\n' "$strip_err"
    exit 1
fi
echo "PASS [build] strip must be a boolean"

# [gc] in baf.toml sets the collector's starting goal and memory limit, and
# BAF_GC_GOAL and BAF_MEMORY_LIMIT override them at run time.
gc_dir="$tmp_dir/gc_settings"
mkdir -p "$gc_dir"
cat > "$gc_dir/main.baf" <<'BAF'
import (
	"fmt"
	"gc"
)

fn main() void {
	fmt.printf("goal=%d limit=%d\n", gc.set_goal(100), gc.set_memory_limit(0))
}
BAF
gc_expect() {
    local label="$1" want="$2" got="$3"
    if [[ "$got" != "$want" ]]; then
        printf 'FAIL %s: want %q, got %q\n' "$label" "$want" "$got"
        exit 1
    fi
    echo "PASS $label"
}
printf 'name = "gc_demo"\n' > "$gc_dir/baf.toml"
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o defaults)
gc_expect "[gc] defaults" "goal=100 limit=0" "$("$gc_dir/defaults")"
printf 'name = "gc_demo"\n\n[gc]\ngoal = 50\nmemory_limit = "64MiB"\n' > "$gc_dir/baf.toml"
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o tuned)
gc_expect "[gc] goal and memory_limit" "goal=50 limit=67108864" "$("$gc_dir/tuned")"
gc_expect "BAF_GC_GOAL and BAF_MEMORY_LIMIT override [gc]" "goal=-1 limit=2000000000" \
    "$(BAF_GC_GOAL=off BAF_MEMORY_LIMIT=2GB "$gc_dir/tuned")"
gc_expect "an invalid BAF_GC_GOAL is ignored with a warning" \
    $'baf: ignoring BAF_GC_GOAL=lots: expected a percentage or \'off\'\ngoal=50 limit=67108864' \
    "$(BAF_GC_GOAL=lots "$gc_dir/tuned" 2>&1)"
printf 'name = "gc_demo"\n\n[gc]\nmemory_limit = "64 megs"\n' > "$gc_dir/baf.toml"
if gc_err="$(cd "$gc_dir" && "$BAF_BIN" build main.baf -o bad 2>&1)" ||
    [[ "$gc_err" != *"[gc] 'memory_limit' must be a byte count"* ]]; then
    printf 'FAIL [gc] memory_limit must be a size:\n%s\n' "$gc_err"
    exit 1
fi
echo "PASS [gc] memory_limit must be a size"

if manifest_diag="$(cd "$tmp_dir" && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$manifest_diag" != *"baf.toml not found"* ]]; then
    echo "FAIL manifest lookup should start from the working directory: $manifest_diag"
    exit 1
fi
cd "$tmp_dir"
cat > baf.toml <<'EOF'
name = 'baf_e2e' # Project-local import prefix.
EOF

# Repeated builds reuse objects, including the separate debug runtime object.
(
    export BAF_CACHE_DIR="$tmp_dir/build-cache"
    mkdir -p cache-app/lib
    cat > cache-app/main.baf <<'EOF'
import (
    "baf_e2e/cache-app/lib"
    "fmt"
)
fn main() void { fmt.printf("%d\n", lib.value()) }
EOF
    printf 'pub fn value() i64 { return 1 }\n' > cache-app/lib/value.baf
    for profile in debug optimized; do
        "$BAF_BIN" build cache-app/main.baf "--$profile" -o "cold-$profile"
        "$BAF_BIN" build cache-app/main.baf "--$profile" -o "warm-$profile"
        cmp "cold-$profile" "warm-$profile"
        [[ "$(./warm-"$profile")" == 1 ]]
    done
    [[ "$(find "$BAF_CACHE_DIR" -name program.o | wc -l)" == 2 ]]
    [[ "$(find "$BAF_CACHE_DIR" -name runtime.o | wc -l)" == 1 ]]

    # Preserve size and modification time to exercise content-based invalidation.
    cp -p cache-app/lib/value.baf old-source
    printf 'pub fn value() i64 { return 2 }\n' > cache-app/lib/value.baf
    touch -r old-source cache-app/lib/value.baf
    for profile in debug optimized; do
        [[ "$("$BAF_BIN" run cache-app/main.baf "--$profile")" == 2 ]]
    done
    [[ "$(find "$BAF_CACHE_DIR" -name program.o | wc -l)" == 4 ]]

    # A newly discovered file must invalidate a formerly valid package.
    printf 'pub fn value() i64 { return 3 }\n' > cache-app/lib/duplicate.baf
    if "$BAF_BIN" build cache-app/main.baf --debug -o invalid-cache-output >/dev/null 2>&1; then
        echo "FAIL cached build accepted a duplicate function"
        exit 1
    fi
    rm cache-app/lib/duplicate.baf
    [[ "$("$BAF_BIN" run cache-app/main.baf --debug)" == 2 ]]

    # A cached test executable must still report fresh results on every run.
    printf 'fn test_value() void {}\n' > cache-app/cache.test.baf
    for _ in 1 2; do
        test_result="$("$BAF_BIN" test cache-app)"
        [[ "$test_result" == '1 passed, 0 failed' ]]
    done

    # Failure to create the cache is harmless.
    touch unavailable-cache
    [[ "$(BAF_CACHE_DIR="$PWD/unavailable-cache" "$BAF_BIN" run cache-app/main.baf)" == 2 ]]
)
echo "PASS compiled object cache and invalidation"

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

# Verify build defaults to optimized and accepts an explicit debug profile.
"$BAF_BIN" build "$E2E_DIR/gc_optimization.baf" --report-escapes -o "$tmp_dir/build_optimized" 2> "$tmp_dir/optimized_escapes"
"$BAF_BIN" build "$E2E_DIR/gc_optimization.baf" --debug --report-escapes -o "$tmp_dir/build_debug" 2> "$tmp_dir/debug_escapes"
if [[ "$("$tmp_dir/build_optimized")" != "$GC_OPT_EXPECTED" ||
      "$("$tmp_dir/build_debug")" != "$GC_OPT_DEBUG_EXPECTED" ]]; then
    echo "FAIL baf build profile selection"
    exit 1
fi
echo "PASS baf build profile selection"

# Escapes are reported after stack promotion, with a source location.
optimized_escapes="$(< "$tmp_dir/optimized_escapes")"
debug_escapes="$(< "$tmp_dir/debug_escapes")"
if [[ "$optimized_escapes" != *"gc_optimization.baf:70:"*"new(i64) escapes to heap"* ||
      "$optimized_escapes" != *"gc_optimization.baf:126:"*"variable 'current' escapes to heap"* ||
      "$optimized_escapes" == *"gc_optimization.baf:58:"* ||
      "$optimized_escapes" == *"gc_optimization.baf:61:"* ||
      "$debug_escapes" != *"gc_optimization.baf:58:"*"new(i64) escapes to heap (debug build)"* ||
      "$debug_escapes" != *"gc_optimization.baf:61:"*"variable 'x' escapes to heap (debug build)"* ]]; then
    printf 'FAIL --report-escapes profile selection\n%s\n%s\n' "$optimized_escapes" "$debug_escapes"
    exit 1
fi

escape_dir="$tmp_dir/escape-report"
mkdir -p "$escape_dir/lib"
cat > "$escape_dir/main.baf" <<'EOF'
import "baf_e2e/escape-report/lib"
fn main() void {
    p := lib.pointer(i64(42))
    if *p != 42 { panic("wrong result") }
}
EOF
cat > "$escape_dir/lib/lib.baf" <<'EOF'
pub fn pointer<T>(value T) *T {
    return &value
}
EOF
"$BAF_BIN" build "$escape_dir" --emit-ir --report-escapes > "$tmp_dir/escape_ir" 2> "$tmp_dir/escapes"
"$BAF_BIN" build "$escape_dir" --emit-ir > "$tmp_dir/plain_ir" 2> "$tmp_dir/plain_stderr"
if [[ "$(< "$tmp_dir/escapes")" != *"$escape_dir/lib/lib.baf:1:"*"variable 'value' escapes to heap"* ||
      -s "$tmp_dir/plain_stderr" ]] ||
   ! cmp -s "$tmp_dir/escape_ir" "$tmp_dir/plain_ir"; then
    echo "FAIL --report-escapes imported generic or IR output"
    cat "$tmp_dir/escapes"
    exit 1
fi
echo "PASS --report-escapes"

# Check directory builds and both default and explicit import aliases.
app_dir="$tmp_dir/folder-app"
mkdir -p "$app_dir/feature-kit" "$app_dir/package"
cat > "$app_dir/main.baf" <<'EOF'
import (
    tools "baf_e2e/folder-app/feature-kit"
    "baf_e2e/folder-app/package"
)
fn main() void {
    if tools.value() + package.value() != expected() {
        panic("wrong answer")
    }
}
EOF
cat > "$app_dir/helper.linux.baf" <<'EOF'
fn expected() i64 { return 42 }
EOF
cat > "$app_dir/helper.darwin.baf" <<'EOF'
import "missing-platform-dependency"
fn expected() i64 { return 0 }
EOF
cat > "$app_dir/feature-kit/value.baf" <<'EOF'
pub fn value() i64 { return 20 }
EOF
cat > "$app_dir/package/value.baf" <<'EOF'
pub fn value() i64 { return base() + 1 }
EOF
cat > "$app_dir/package/helper.baf" <<'EOF'
fn base() i64 { return 21 }
EOF
(cd "$app_dir" && "$BAF_BIN" run baf_e2e/folder-app)
printf '%s' '{"helper.windows.baf":"not valid Baf source"}' |
    (cd "$app_dir" && "$BAF_BIN" check main.baf --overlay)
if target_diag="$("$BAF_BIN" check "$app_dir/helper.darwin.baf" 2>&1)" ||
    [[ "$target_diag" != *"does not match target"* ]]; then
    echo "FAIL explicit file for a different target: $target_diag"
    exit 1
fi
cat > "$app_dir/helper.linux.test.baf" <<'EOF'
import "testing"
fn test_expected(t *testing.T) void {
    t.assert(expected() == 42, "wrong answer")
}
EOF
cat > "$app_dir/helper.darwin.test.baf" <<'EOF'
import "missing-platform-dependency"
EOF
for test_path in "$app_dir" "$app_dir/helper.linux.test.baf"; do
    test_out="$("$BAF_BIN" test "$test_path")"
    if [[ "$test_out" != $'1 passed, 0 failed' ]]; then
        echo "FAIL target-specific tests for $test_path: $test_out"
        exit 1
    fi
done
cat > "$tmp_dir/missing_alias.baf" <<'EOF'
import "baf_e2e/folder-app/feature-kit"
fn main() void {}
EOF
if alias_diag="$("$BAF_BIN" check "$tmp_dir/missing_alias.baf" 2>&1)" ||
    [[ "$alias_diag" != *"needs an explicit alias"* ]]; then
    echo "FAIL invalid default import alias: $alias_diag"
    exit 1
fi
echo "PASS directory packages, target-specific files, and import aliases"

# Verify module boundaries, qualified roots, and import path validation.
mkdir -p nested/config
cat > nested/baf.toml <<'EOF'
name = "example.com/nested"
EOF
cat > nested/main.baf <<'EOF'
import "example.com/nested/config"
import "fmt"

fn main() void {
    fmt.println(config.message())
}
EOF
printf 'pub fn message() str { return "nested" }\n' > nested/config/config.baf
if [[ "$(cd nested && "$BAF_BIN" run example.com/nested)" != nested ]]; then
    echo "FAIL nearest manifest or qualified module import"
    exit 1
fi
if module_diag="$("$BAF_BIN" resolve-import baf_e2e/nested/config 2>&1)" ||
    [[ "$module_diag" != *"in a nested project"* ]]; then
    echo "FAIL nested project boundary: $module_diag"
    exit 1
fi
if module_diag="$("$BAF_BIN" check ./nested/config 2>&1)" ||
    [[ "$module_diag" != *"in a nested project"* ]]; then
    echo "FAIL nested project boundary for a directory argument: $module_diag"
    exit 1
fi
for import_path in ./folder-app ../folder-app baf_e2e/folder-app/../priv std/fmt; do
    printf 'import "%s"\nfn main() void {}\n' "$import_path" > bad_import.baf
    if "$BAF_BIN" check bad_import.baf >/dev/null 2>&1; then
        echo "FAIL accepted invalid import $import_path"
        exit 1
    fi
done
mkdir -p collision/config collision/http
printf 'name = "net"\n' > collision/baf.toml
printf 'pub fn value() i64 { return 1 }\n' > collision/config/config.baf
cp collision/config/config.baf collision/http/http.baf
if [[ "$(cd collision && "$BAF_BIN" resolve-import net/config)" != "$tmp_dir/collision/config" ]]; then
    echo "FAIL project import with a standard library prefix"
    exit 1
fi
if collision_diag="$(cd collision && "$BAF_BIN" resolve-import net/http 2>&1)" ||
    [[ "$collision_diag" != *"ambiguous import 'net/http'"* ]]; then
    echo "FAIL ambiguous standard library import: $collision_diag"
    exit 1
fi
mkdir invalid-manifest
printf 'name = "./invalid"\n' > invalid-manifest/baf.toml
if manifest_diag="$(cd invalid-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$manifest_diag" != *"expected 'name' to be a valid package path"* ]]; then
    echo "FAIL invalid nearest manifest: $manifest_diag"
    exit 1
fi
echo "PASS project manifest and import resolution"

# Route inferred HTTPS URLs to local Git fixtures for dependency resolution.
helper_repo="$tmp_dir/text-helper"
tools_repo="$tmp_dir/text-tools"
dep_app="$tmp_dir/dep-app"
dep_gitconfig="$tmp_dir/dependency-gitconfig"
mkdir -p "$helper_repo" "$tools_repo/detail" "$dep_app"
git config --file "$dep_gitconfig" protocol.file.allow always
git config --file "$dep_gitconfig" --add "url.file://$helper_repo.insteadOf" https://example.test/text-helper
git config --file "$dep_gitconfig" --add "url.file://$tools_repo.insteadOf" https://example.test/text_tools
run_dep_baf() (
    cd "$dep_app"
    GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL="$dep_gitconfig" GIT_CONFIG_COUNT=0 "$BAF_BIN" "$@"
)
write_dependency() {
    cat > "$dep_app/baf.toml" <<EOF
name = "dep_app"
[dependencies]
"${2:-example.test/text_tools}" = "$1"
EOF
}
commit_fixture() {
    git -C "$1" add .
    git -C "$1" -c user.name=Baf -c user.email=baf@example.test -c commit.gpgsign=false commit -qm "$2"
}
git -C "$helper_repo" init -q --template=
printf 'name = "example.test/text-helper"\n' > "$helper_repo/baf.toml"
printf 'pub fn value() i64 { return 21 }\n' > "$helper_repo/helper.baf"
commit_fixture "$helper_repo" helper
git -C "$helper_repo" -c tag.gpgsign=false tag v1.0.0

git -C "$tools_repo" init -q --template=
cat > "$tools_repo/baf.toml" <<'EOF'
name = "example.test/text_tools"
[dependencies]
"example.test/text-helper" = "v1.0.0"
EOF
cat > "$tools_repo/tools.baf" <<'EOF'
import "example.test/text_tools/detail"
import helper "example.test/text-helper"
pub fn value() i64 { return detail.value() + helper.value() }
EOF
printf 'pub fn value() i64 { return 21 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" first-release
git -C "$tools_repo" -c user.name=Baf -c user.email=baf@example.test -c tag.gpgsign=false tag -am 'first release' 1.0.0
printf 'pub fn value() i64 { return 30 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" untagged
untagged_commit="$(git -C "$tools_repo" rev-parse HEAD)"
printf 'pub fn value() i64 { return 100 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" second-release
git -C "$tools_repo" branch release/next
git -C "$tools_repo" branch 1.0.0

write_dependency 1.0.0
cat > "$dep_app/main.baf" <<'EOF'
import "fmt"
import "example.test/text_tools"
fn main() void { fmt.println(fmt.sprintf("%d", text_tools.value())) }
EOF
if [[ "$(run_dep_baf run dep_app)" != 42 ]]; then
    echo "FAIL Git dependency tag, subpackage, or transitive dependency"
    exit 1
fi
if [[ "$(run_dep_baf resolve-import example.test/text_tools/detail)" != \
      "$dep_app"/.baf/deps/*/text_tools/detail ]]; then
    echo "FAIL resolve-import for a dependency subpackage"
    exit 1
fi
for import_path in example.test/text-tools example.test/text-helper; do
    if run_dep_baf resolve-import "$import_path" >/dev/null 2>&1; then
        echo "FAIL resolved undeclared dependency $import_path"
        exit 1
    fi
done
for branch in release/next refs/heads/1.0.0; do
    write_dependency "$branch"
    if [[ "$(run_dep_baf run dep_app)" != 121 ]]; then
        echo "FAIL Git dependency branch $branch"
        exit 1
    fi
done
write_dependency "$untagged_commit"
if [[ "$(run_dep_baf run dep_app)" != 51 ]]; then
    echo "FAIL Git dependency commit hash"
    exit 1
fi
write_dependency missing
if dep_diag="$(run_dep_baf check dep_app 2>&1)" ||
    [[ "$dep_diag" != *"no Git tag or branch 'missing' found at https://example.test/text_tools"* ]]; then
    echo "FAIL missing Git revision diagnostic: $dep_diag"
    exit 1
fi
git config --file "$dep_gitconfig" --add "url.file://$tools_repo.insteadOf" https://example.test/text-tools
write_dependency 1.0.0 example.test/text-tools
if dep_diag="$(run_dep_baf resolve-import example.test/text-tools 2>&1)" ||
    [[ "$dep_diag" != *"dependency 'example.test/text-tools' has name 'example.test/text_tools'"* ]]; then
    echo "FAIL mismatched dependency name: $dep_diag"
    exit 1
fi
cat > "$dep_app/baf.toml" <<'EOF'
name = "dep_app"
[dependencies]
"example.test/text_tools" = { url = "https://example.test/text_tools", version = "1.0.0" }
EOF
if dep_diag="$(run_dep_baf check dep_app 2>&1)" ||
    [[ "$dep_diag" != *"must be a Git tag, branch, or full commit hash string"* ]]; then
    echo "FAIL accepted a dependency URL table: $dep_diag"
    exit 1
fi
write_dependency release/next
mv "$tools_repo" "$tools_repo.offline"
mv "$helper_repo" "$helper_repo.offline"
if [[ "$(run_dep_baf run dep_app)" != 121 ]]; then
    echo "FAIL cached dependencies should work offline"
    exit 1
fi
echo "PASS Git dependency tags, branches, commit hashes, and exact import paths"

printf 'package main\nfn main() void {}\n' > "$tmp_dir/removed_header.baf"
if header_diag="$("$BAF_BIN" check "$tmp_dir/removed_header.baf" 2>&1)" ||
    [[ "$header_diag" != *"expected top-level declaration, got 'package'"* ]]; then
    echo "FAIL removed package declaration: $header_diag"
    exit 1
fi
echo "PASS package declarations are rejected"

printf 'startup failed\n' > "$tmp_dir/main_error_expected"
for profile in --debug --optimized; do
    if [[ "$profile" == "--debug" ]]; then
        main_command=("$BAF_BIN" run "$E2E_DIR/main_error.baf" "$profile")
    else
        "$BAF_BIN" build "$E2E_DIR/main_error.baf" "$profile" -o "$tmp_dir/main_error"
        main_command=("$tmp_dir/main_error")
    fi

    if ! main_out="$(BAF_TEST_MAIN_ERROR=0 "${main_command[@]}" 2>"$tmp_dir/main_error_stderr")" ||
        [[ "$main_out" != "deferred" || -s "$tmp_dir/main_error_stderr" ]]; then
        echo "FAIL ($profile) nil main error: $main_out"
        cat "$tmp_dir/main_error_stderr"
        exit 1
    fi

    main_rc=0
    main_out="$(BAF_TEST_MAIN_ERROR=1 "${main_command[@]}" 2>"$tmp_dir/main_error_stderr")" || main_rc=$?
    if [[ "$main_rc" != 1 || "$main_out" != $'deferred\ntask finished' ]] ||
        ! cmp -s "$tmp_dir/main_error_expected" "$tmp_dir/main_error_stderr"; then
        echo "FAIL ($profile) non-nil main error (rc=$main_rc): $main_out"
        cat "$tmp_dir/main_error_stderr"
        exit 1
    fi
    echo "PASS ($profile) main error exit status and output"
done

for signature in 'fn main(arg i64) error { return nil }' 'fn main() i64 { return 0 }' \
    'fn main() (i64, error) { return 0, nil }'; do
    printf '%s\n' "$signature" > "$tmp_dir/bad_main.baf"
    if main_diag="$("$BAF_BIN" check "$tmp_dir/bad_main.baf" 2>&1)" ||
        [[ "$main_diag" != *"fn main must have signature"* ]]; then
        echo "FAIL invalid main signature: $signature"
        printf '%s\n' "$main_diag"
        exit 1
    fi
done
echo "PASS invalid main signatures rejected"

# Verify baf check rejects invalid source with non-zero exit code
cat > "$tmp_dir/bad_type.baf" <<'EOF'
fn main() void {
    x := 1 + "bad"
}
EOF
if "$BAF_BIN" check "$tmp_dir/bad_type.baf" >/dev/null 2>&1; then
    echo "FAIL baf check unexpectedly succeeded on invalid file"
    exit 1
fi
echo "PASS baf check error rejection"

# Verify removed unsized/legacy builtin type names are rejected
for removed_ty in int uint byte string; do
    cat > "$tmp_dir/bad_${removed_ty}.baf" <<EOF
fn main() void {
    var x ${removed_ty}
    _ = x
}
EOF
    if "$BAF_BIN" check "$tmp_dir/bad_${removed_ty}.baf" >/dev/null 2>&1; then
        echo "FAIL removed type '${removed_ty}' was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS removed builtin types rejection"

# Both formatting functions reject invalid format strings and argument lists.
for formatter in printf sprintf; do
    for args in '("%d", "hi")' '("%t", 1)' '("%s", 42)' '("%d %s", 1)' '("%z", 1)' '(123)' '()'; do
        cat > "$tmp_dir/bad_format.baf" <<EOF
import "fmt"
fn main() void { fmt.${formatter}${args} }
EOF
        if "$BAF_BIN" check "$tmp_dir/bad_format.baf" >/dev/null 2>&1; then
            echo "FAIL fmt.${formatter}${args} was unexpectedly accepted"
            exit 1
        fi
    done
    echo "PASS fmt.${formatter} negative checks"
done

# Verify baf check succeeds on std packages
"$BAF_BIN" check "$STD_DIR/sys/sys.baf"
"$BAF_BIN" check "$STD_DIR/errors/errors.baf"
"$BAF_BIN" check "$STD_DIR/io/io.baf"
"$BAF_BIN" check "$STD_DIR/bytes/bytes.baf"
"$BAF_BIN" check "$STD_DIR/strings/strings.baf"
"$BAF_BIN" check "$STD_DIR/strconv/strconv.baf"
"$BAF_BIN" check "$STD_DIR/bufio/bufio.baf"
"$BAF_BIN" check "$STD_DIR/encoding/json/json.baf"
"$BAF_BIN" check "$STD_DIR/fmt/fmt.baf"
"$BAF_BIN" check "$STD_DIR/testing/testing.baf"
"$BAF_BIN" check "$STD_DIR/sync/sync.baf"
"$BAF_BIN" check "$STD_DIR/task/task.baf"
"$BAF_BIN" check "$STD_DIR/time/time.baf"
"$BAF_BIN" check "$STD_DIR/os"
"$BAF_BIN" check "$STD_DIR/net"
"$BAF_BIN" check "$STD_DIR/net/url"
"$BAF_BIN" check "$STD_DIR/net/http"
echo "PASS baf check std packages"

# Verify compiled executable is a standalone static ELF binary with zero libc/libstdc++
"$BAF_BIN" build "$E2E_DIR/printf.baf" -o "$tmp_dir/printf_bin"
if command -v readelf >/dev/null 2>&1; then
    dyn_out="$(readelf -d "$tmp_dir/printf_bin" 2>&1 || true)"
    if [[ "$dyn_out" == *"NEEDED"* ]]; then
        echo "FAIL binary unexpectedly has dynamic library dependencies:"
        printf '%s\n' "$dyn_out"
        exit 1
    fi
    phdrs="$(readelf -l "$tmp_dir/printf_bin" 2>&1 || true)"
    if [[ "$phdrs" == *"INTERP"* ]]; then
        echo "FAIL binary unexpectedly has PT_INTERP dynamic linker"
        exit 1
    fi
fi
if ldd "$tmp_dir/printf_bin" >/dev/null 2>&1; then
    echo "FAIL ldd reported dynamic executable (expected static zero-libc ELF)"
    exit 1
fi
echo "PASS zero-libc static ELF binary check"

# Verify unknown intrinsics and invalid operations on 'any' are rejected.
cat > "$tmp_dir/bad_intrinsic.baf" <<'EOF'
pub intrinsic fn nope() void
fn main() void {}
EOF
if "$BAF_BIN" check "$tmp_dir/bad_intrinsic.baf" >/dev/null 2>&1; then
    echo "FAIL unknown intrinsic was unexpectedly accepted"
    exit 1
fi
cat > "$tmp_dir/bad_any_key.baf" <<'EOF'
fn main() void {
    _ = make(map[any]str)
}
EOF
if "$BAF_BIN" check "$tmp_dir/bad_any_key.baf" >/dev/null 2>&1; then
    echo "FAIL 'any' map key was unexpectedly accepted"
    exit 1
fi
cat > "$tmp_dir/bad_unbox.baf" <<'EOF'
fn main() void {
    value, _ := unbox<i64>("text")
    _ = value
}
EOF
if "$BAF_BIN" check "$tmp_dir/bad_unbox.baf" >/dev/null 2>&1; then
    echo "FAIL unbox of non-any value was unexpectedly accepted"
    exit 1
fi
echo "PASS unknown intrinsic and invalid 'any' operations"

# Verify cross-package private visibility enforcement (function, field, method)
mkdir -p "$tmp_dir/priv"
cat > "$tmp_dir/priv/priv.baf" <<'EOF'
pub type Box struct {
    secret i64
}
pub fn make_box() *Box {
    return new(Box)
}
fn hidden() i64 {
    return 1
}
fn (b *Box) hidden_m() i64 {
    return b.secret
}
pub fn take_box(b Box) i64 {
    return 0
}
type Hidden struct {
    pub n i64
}
pub fn take_hidden(h Hidden) i64 {
    return h.n
}
EOF

cat > "$tmp_dir/call_priv_fn.baf" <<'EOF'
import "baf_e2e/priv"
fn main() void {
    _ = priv.hidden()
}
EOF
if "$BAF_BIN" check "$tmp_dir/call_priv_fn.baf" >/dev/null 2>&1; then
    echo "FAIL private function access was not rejected"
    exit 1
fi

cat > "$tmp_dir/access_priv_field.baf" <<'EOF'
import "baf_e2e/priv"
fn main() void {
    b := priv.make_box()
    _ = b.secret
}
EOF
if "$BAF_BIN" check "$tmp_dir/access_priv_field.baf" >/dev/null 2>&1; then
    echo "FAIL private field access was not rejected"
    exit 1
fi

cat > "$tmp_dir/call_priv_method.baf" <<'EOF'
import "baf_e2e/priv"
fn main() void {
    b := priv.make_box()
    _ = b.hidden_m()
}
EOF
if "$BAF_BIN" check "$tmp_dir/call_priv_method.baf" >/dev/null 2>&1; then
    echo "FAIL private method access was not rejected"
    exit 1
fi
for lit_case in "priv.take_box({secret: 1})" "priv.take_box({1})" "priv.take_hidden({n: 1})"; do
    cat > "$tmp_dir/priv_inferred_lit.baf" <<EOF
import "baf_e2e/priv"
fn main() void {
    _ = $lit_case
}
EOF
    if "$BAF_BIN" check "$tmp_dir/priv_inferred_lit.baf" >/dev/null 2>&1; then
        echo "FAIL private struct or field in an inferred struct literal was not rejected: $lit_case"
        exit 1
    fi
done
echo "PASS cross-package private visibility rejection"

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
if [[ "$bench_out" != "allocs "*" ns/op "*" 32.00 B/op "*" 1.00 allocs/op" ]]; then
    echo "FAIL benchmark allocation totals after reset and collection: $bench_out"
    exit 1
fi
echo "PASS benchmark allocation totals"

# Verify negative checks for closures, multi-return, defer, switch, and generics
cat > "$tmp_dir/bad_comparable.baf" <<'EOF'
type Set<K comparable> struct { v i64 }
fn main() void { var s Set<[]i64>; _ = s }
EOF
cat > "$tmp_dir/bad_tuple_var.baf" <<'EOF'
fn pair() (i64, i64) { return 1, 2 }
fn main() void { x := pair(); _ = x }
EOF
cat > "$tmp_dir/bad_defer.baf" <<'EOF'
fn main() void { defer 123 }
EOF
cat > "$tmp_dir/bad_spawn.baf" <<'EOF'
fn foo() void {}
fn main() void { spawn foo() }
EOF
cat > "$tmp_dir/bad_switch_default.baf" <<'EOF'
fn main() void { switch 1 { default: default: } }
EOF
cat > "$tmp_dir/bad_fn_cmp.baf" <<'EOF'
fn f() void {}
fn main() void { a := f; b := f; _ = (a == b) }
EOF
cat > "$tmp_dir/bad_legacy_fn_lit.baf" <<'EOF'
fn main() void {
    f := fn(x i64) i64 { return x + 1 }
    _ = f
}
EOF
cat > "$tmp_dir/bad_omit_void_fn.baf" <<'EOF'
fn main() {}
EOF
cat > "$tmp_dir/bad_omit_void_iface.baf" <<'EOF'
type I interface { m() }
fn main() void {}
EOF
cat > "$tmp_dir/bad_omit_void_fnty.baf" <<'EOF'
fn f(cb fn()) void {}
fn main() void {}
EOF
cat > "$tmp_dir/bad_void_box.baf" <<'EOF'
type Box<T> struct { v T }
fn main() void { var b Box<void>; _ = b }
EOF
for bad_new in bad_comparable bad_tuple_var bad_defer bad_spawn bad_switch_default bad_fn_cmp bad_legacy_fn_lit bad_omit_void_fn bad_omit_void_iface bad_omit_void_fnty bad_void_box; do
    if "$BAF_BIN" check "$tmp_dir/${bad_new}.baf" >/dev/null 2>&1; then
        echo "FAIL ${bad_new}.baf was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS negative checks for new features"

# Verify negative checks for interfaces, char literals, slice conversions, and copy
cat > "$tmp_dir/bad_iface_missing.baf" <<'EOF'
type S interface { foo() i64 }
type A struct{}
fn main() void { var x S = A{}; _ = x }
EOF
cat > "$tmp_dir/bad_iface_ptr_recv.baf" <<'EOF'
type S interface { foo() i64 }
type A struct{}
fn (a *A) foo() i64 { return 1 }
fn main() void { var x S = A{}; _ = x }
EOF
cat > "$tmp_dir/bad_iface_priv.baf" <<'EOF'
import "baf_e2e/priv"
type HiddenIface interface { hidden_m() i64 }
fn main() void {
    b := priv.make_box()
    var x HiddenIface = b
    _ = x
}
EOF
cat > "$tmp_dir/bad_conv_slice.baf" <<'EOF'
fn main() void { _ = []i64("abc") }
EOF
cat > "$tmp_dir/bad_conv_str.baf" <<'EOF'
fn main() void { _ = str([]i64{1}) }
EOF
cat > "$tmp_dir/bad_copy_str_i64.baf" <<'EOF'
fn main() void { _ = copy([]i64{1}, "hi") }
EOF
cat > "$tmp_dir/bad_copy_mismatch.baf" <<'EOF'
fn main() void { _ = copy([]i64{1}, []u8{1}) }
EOF
cat > "$tmp_dir/bad_char_empty.baf" <<'EOF'
fn main() void { c := ''; _ = c }
EOF
cat > "$tmp_dir/bad_char_multi.baf" <<'EOF'
fn main() void { c := 'ab'; _ = c }
EOF
for bad_ic in bad_iface_missing bad_iface_ptr_recv bad_iface_priv bad_conv_slice bad_conv_str bad_copy_str_i64 bad_copy_mismatch bad_char_empty bad_char_multi; do
    if "$BAF_BIN" check "$tmp_dir/${bad_ic}.baf" >/dev/null 2>&1; then
        echo "FAIL ${bad_ic}.baf was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS negative checks for interfaces, conversions, copy, and char literals"

# Verify negative checks for unbox and switch type
cat > "$tmp_dir/bad_tsw_impossible.baf" <<'EOF'
import "io"
fn f(r io.Reader) void {
    switch type r {
    case i64:
    }
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_tsw_duplicate.baf" <<'EOF'
fn f(x any) void {
    switch type x {
    case i64, str:
    case i64:
    }
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_tsw_unreachable.baf" <<'EOF'
type I interface { m() i64 }
type A struct {}
fn (a A) m() i64 { return 1 }
fn f(i I) void {
    switch type i {
    case I:
    case A:
    }
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_tsw_nil_twice.baf" <<'EOF'
fn f(x any) void {
    switch type x {
    case nil:
    case nil:
    }
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_tsw_concrete.baf" <<'EOF'
fn f(x i64) void {
    switch type v := x {
    }
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_unbox_impossible.baf" <<'EOF'
import "io"
fn f(r io.Reader) void { _, _ = unbox<i64>(r) }
fn main() void {}
EOF
cat > "$tmp_dir/bad_unbox_concrete.baf" <<'EOF'
fn f(x i64) void { _, _ = unbox<i64>(x) }
fn main() void {}
EOF
for bad_dyn in bad_tsw_impossible bad_tsw_duplicate bad_tsw_unreachable bad_tsw_nil_twice bad_tsw_concrete bad_unbox_impossible bad_unbox_concrete; do
    if "$BAF_BIN" check "$tmp_dir/${bad_dyn}.baf" >/dev/null 2>&1; then
        echo "FAIL ${bad_dyn}.baf was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS negative checks for unbox and switch type"

# Verify negative checks for attributes and comptime introspection
cat > "$tmp_dir/bad_attr_non_attr.baf" <<'EOF'
type Plain struct { x i64 }
type A struct {
    @Plain{x: 1}
    pub v i64
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_attr_typo.baf" <<'EOF'
import "encoding/json"
type A struct {
    @json.Field{omitemtpy: true}
    pub v i64
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_attr_type.baf" <<'EOF'
import "encoding/json"
type A struct {
    @json.Field{omit_empty: "yes"}
    pub v i64
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_attr_dup.baf" <<'EOF'
import "encoding/json"
type A struct {
    @json.Field{name: "a"}
    @json.Field{name: "b"}
    pub v i64
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_attr_nonconst.baf" <<'EOF'
import "encoding/json"
fn rt() str { return "x" }
type A struct {
    @json.Field{name: rt()}
    pub v i64
}
fn main() void {}
EOF
cat > "$tmp_dir/bad_attr_iface.baf" <<'EOF'
attr type Bad interface { f() i64 }
fn main() void {}
EOF
for bad_at in bad_attr_non_attr bad_attr_typo bad_attr_type bad_attr_dup bad_attr_nonconst bad_attr_iface; do
    if "$BAF_BIN" check "$tmp_dir/${bad_at}.baf" >/dev/null 2>&1; then
        echo "FAIL ${bad_at}.baf was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS negative checks for attributes and comptime"

# Verify that std/hint reaches the IR, and that the slow paths of std/sync stay out of line.
hint_attrs() {
    local group
    group="$(grep -Eo "^define [^@]*@$2\([^{]*#[0-9]+" <<< "$1" | grep -Eo '#[0-9]+$')" || return 1
    grep -E "^attributes $group = " <<< "$1"
}
hint_ir="$("$BAF_BIN" build "$E2E_DIR/hints.baf" --debug --emit-ir)"
for want in 'define internal preserve_mostcc i64 @baf_fn_p[0-9]+_bump\(' \
            'call preserve_mostcc i64 @baf_fn_p[0-9]+_bump\(' \
            '@llvm\.expect\.i1\(i1 %[^,]+, i1 false\)' \
            '@llvm\.expect\.i1\(i1 %[^,]+, i1 true\)'; do
    if ! grep -Eq "$want" <<< "$hint_ir"; then
        echo "FAIL hints.baf IR is missing /$want/"
        exit 1
    fi
done
for fn_attr in 'baf_fn_p[0-9]+_grow|cold noinline' 'baf_mono_p[0-9]+_pick_[0-9]+|cold noinline' \
               'baf_fn_p[0-9]+_twice|noinline'; do
    if [[ "$(hint_attrs "$hint_ir" "${fn_attr%%|*}")" != *"{ ${fn_attr#*|} "* ]]; then
        echo "FAIL hints.baf IR: ${fn_attr%%|*} lacks '${fn_attr#*|}'"
        exit 1
    fi
done
cat > "$tmp_dir/hint_sync.baf" <<'EOF'
import "sync"
fn main() void {
    var mu sync.Mutex
    mu.lock()
    mu.unlock()
}
EOF
sync_ir="$("$BAF_BIN" build "$tmp_dir/hint_sync.baf" --optimized --emit-ir)"
for fn in lock_slow unlock_slow; do
    if [[ "$(hint_attrs "$sync_ir" "baf_m_p[0-9]+_Mutex_$fn")" != *"cold noinline"* ]]; then
        echo "FAIL sync.Mutex.$fn is not cold and out of line"
        exit 1
    fi
done
echo "PASS std/hint IR"

# Verify misuse of std/hint
hint_case=0
while IFS='|' read -r hint_src hint_error; do
    hint_case=$((hint_case + 1))
    hint_file="$tmp_dir/bad_hint_$hint_case.baf"
    printf 'import "hint"\n%b\nfn main() void {}\n' "$hint_src" > "$hint_file"
    if hint_diag="$("$BAF_BIN" check "$hint_file" 2>&1)" || [[ "$hint_diag" != *"error: $hint_error"* ]]; then
        echo "FAIL hint check for '$hint_src': $hint_diag"
        exit 1
    fi
done <<'EOF'
@hint.Cold{}\n@hint.NoInline{}\nfn f() void {}|function 'f' does not need '@hint.NoInline'
@hint.PreserveMost{}\ntype S struct {}|attribute '@PreserveMost' only applies to functions
type S struct {\n    @hint.Cold{}\n    x i64\n}|attribute '@Cold' only applies to functions
type S struct {}\n@hint.PreserveMost{}\nfn (s S) m() void {}|function 'm' is a method and cannot use '@hint.PreserveMost'
@hint.PreserveMost{}\nfn p<T>(x T) void {}\nfn q() void { p(1) }|function 'p' is generic and cannot use '@hint.PreserveMost'
@hint.Cold{}\nextern fn baf_x() void|function 'baf_x' is defined outside Baf
attr type Mine struct {}\n@Mine{}\nfn f() void {}|attribute '@Mine' cannot be applied to a function
@hint.Cold{}\nvar x i64 = 1|attributes are only supported on functions
fn f(x i64) void { _ = hint.likely(x) }|argument 1 to likely has type 'i64'
EOF
echo "PASS negative checks for std/hint"

# Verify package-level initializers that are not compile-time values are rejected
global_case=0
while IFS= read -r global_init; do
    global_case=$((global_case + 1))
    global_file="$tmp_dir/bad_global_init_$global_case.baf"
    cat > "$global_file" <<EOF
type Shape interface { area() i64 }
type Square struct { side i64 }
fn (s Square) area() i64 { return s.side * s.side }
type Holder struct { n i64; ref *Holder; shape Shape; value any }
fn f() i64 { return 4 }
fn nothing() void {}
var g Holder
$global_init
fn main() void {}
EOF
    if global_diag="$("$BAF_BIN" check "$global_file" 2>&1)" ||
        [[ "$global_diag" != *":8:"*"initializer of package-level 'q' must be a compile-time value or nil"* ]]; then
        echo "FAIL global initializer check for '$global_init': $global_diag"
        exit 1
    fi
done <<'EOF'
var q = f()
const q = f()
var q = nothing()
var q = (f() + 1) * 2
var q = len("abc")
var q = g
var q = g.n
var q = &g
var q = &g.n
var q = new(Holder)
var q = []i64{1, 2}
var q = map[str]i64{"a": 1}
var q = (x i64) => { return x }
var q Shape = Square{side: 1}
var q = Holder{n: f()}
var q = Holder{ref: &g}
var q = Holder{shape: Square{side: 1}}
var q = Holder{value: 1}
var q any = f()
const q = 1 / 0
const q = 1 % 0
const q = 1 << -1
EOF
echo "PASS negative checks for package-level initializers"

# Verify a runtime value that shadows a package constant is not usable at compile time
shadow_case=0
while IFS= read -r shadow_fn; do
    shadow_case=$((shadow_case + 1))
    shadow_file="$tmp_dir/bad_shadow_$shadow_case.baf"
    cat > "$shadow_file" <<EOF
const yes = true
fn f() bool { return false }
$shadow_fn
fn main() void { _ = g<i64>(false) }
EOF
    if shadow_diag="$("$BAF_BIN" check "$shadow_file" 2>&1)" ||
        [[ "$shadow_diag" != *":3:"*"identifier 'yes' is not a compile-time constant"* ]]; then
        echo "FAIL constant shadowing check for '$shadow_fn': $shadow_diag"
        exit 1
    fi
done <<'EOF'
fn g<T>(v bool) bool { const yes = f(); comptime if yes { }; return v }
fn g<T>(v bool) bool { yes := f(); comptime if yes { }; return v }
fn g<T>(yes bool) bool { comptime if yes { }; return yes }
EOF
echo "PASS negative checks for constant shadowing"

# Verify the limits on raw pointers, packed structs, and generic intrinsics
check_unsafe_error() {
    local name="$1" expected="$2" diag
    { echo 'import "unsafe"'; cat; } > "$tmp_dir/$name.baf"
    if diag="$("$BAF_BIN" check "$tmp_dir/$name.baf" 2>&1)" ||
        [[ "$diag" != *"$name.baf:$expected"* ]]; then
        echo "FAIL $name.baf did not report '$expected': $diag"
        exit 1
    fi
}
check_unsafe_error bad_unsafe_ptr "2:24: error: 'unsafe.Ptr' cannot point to 'str'" <<'EOF'
fn main() void { var p unsafe.Ptr<str>; _ = p }
EOF
check_unsafe_error bad_unsafe_ref "5:9: error: 'unsafe.Ptr' cannot point to 'S'" <<'EOF'
type S struct { items []u8 }
fn main() void {
    s := S{}
    _ = unsafe.ptr_of(&s)
}
EOF
check_unsafe_error bad_unsafe_node "2:25: error: 'unsafe.Ptr' cannot point to 'Node'" <<'EOF'
type Node struct { next unsafe.Ptr<Node>; name str }
fn main() void { _ = Node{} }
EOF
check_unsafe_error bad_unsafe_void "2:22: error: type argument of 'unsafe.size_of' cannot be 'void'" <<'EOF'
fn main() void { _ = unsafe.size_of<void>() }
EOF
check_unsafe_error bad_bit_cast_size "2:22: error: 'unsafe.bit_cast' needs types of the same size, but 'f64' has 8 bytes and 'u32' has 4" <<'EOF'
fn main() void { _ = unsafe.bit_cast<u32, f64>(1.0) }
EOF
check_unsafe_error bad_bit_cast_refs "3:22: error: 'unsafe.bit_cast' cannot convert 'S', which contains garbage-collected references" <<'EOF'
type S struct { name str }
fn main() void { _ = unsafe.bit_cast<[2]u64, S>(S{}) }
EOF
check_unsafe_error bad_unsafe_value "2:23: error: cannot use compiler intrinsic 'unsafe.size_of' as a value" <<'EOF'
fn main() void { f := unsafe.size_of<i64>; _ = f }
EOF
check_unsafe_error bad_unsafe_packed "3:1: error: '@unsafe.Packed' struct 'P' cannot contain garbage-collected references" <<'EOF'
@unsafe.Packed{}
type P struct { next *P }
fn main() void { _ = P{} }
EOF
packed_case=0
while IFS= read -r packed_use; do
    packed_case=$((packed_case + 1))
    packed_file="$tmp_dir/bad_packed_addr_$packed_case.baf"
    cat > "$packed_file" <<EOF
import "unsafe"
type Inner struct { x u32 }
fn (i *Inner) touch() void { i.x = 1 }
@unsafe.Packed{}
type P struct { tag u8; size u32; inner Inner }
fn main() void { p := P{}; $packed_use }
EOF
    if packed_diag="$("$BAF_BIN" check "$packed_file" 2>&1)" ||
        [[ "$packed_diag" != *"cannot take address of field"*"in packed struct 'P'"* ]]; then
        echo "FAIL packed address check for '$packed_use': $packed_diag"
        exit 1
    fi
done <<'EOF'
_ = &p.size
q := &p; _ = &q.size
_ = &p.inner.x
p.inner.touch()
f := p.inner.touch; f()
comptime for f := range fields_of<P>() { _ = f.ptr(&p) }
EOF
echo "PASS negative checks for unsafe"

# Verify operand types and memory orderings of atomic operations
atomic_case=0
while IFS='|' read -r atomic_use atomic_error; do
    atomic_case=$((atomic_case + 1))
    atomic_file="$tmp_dir/bad_atomic_$atomic_case.baf"
    cat > "$atomic_file" <<EOF
import "atomic"
fn main() void { n := 0; b := false; f := 1.5; s := "x"; order := atomic.relaxed; $atomic_use; _ = n; _ = b; _ = f; _ = s; _ = order }
EOF
    if atomic_diag="$("$BAF_BIN" check "$atomic_file" 2>&1)" ||
        [[ "$atomic_diag" != *"bad_atomic_$atomic_case.baf:2:"*"error: $atomic_error"* ]]; then
        echo "FAIL atomic check for '$atomic_use': $atomic_diag"
        exit 1
    fi
done <<'EOF'
_ = atomic.load(&n, order)|memory ordering must be a constant such as 'atomic.acquire'
_ = atomic.load(&n, 5)|memory ordering must be a constant such as 'atomic.acquire'
_ = atomic.load(&n, atomic.release)|'atomic.load' cannot use 'release' ordering
atomic.store(&n, 1, atomic.acq_rel)|'atomic.store' cannot use 'acq_rel' ordering
_ = atomic.compare_and_swap(&n, 0, 1, atomic.release, atomic.release)|'atomic.compare_and_swap' cannot use 'release' ordering on failure
atomic.fence(atomic.relaxed)|'atomic.fence' cannot use 'relaxed' ordering
_ = atomic.load(&f, atomic.seq_cst)|'atomic.load' requires an integer or bool type, got 'f64'
_ = atomic.load(&s, atomic.seq_cst)|'atomic.load' requires an integer or bool type, got 'str'
_ = atomic.load<void>(&n, atomic.seq_cst)|
_ = atomic.add(&b, true, atomic.seq_cst)|'atomic.add' requires an integer type, got 'bool'
_ = atomic.add(&n, 1.5, atomic.seq_cst)|
g := atomic.fence; g(atomic.seq_cst)|cannot use compiler intrinsic
EOF
echo "PASS negative checks for atomic"

# Verify that misuse of sync types panics
while IFS='|' read -r sync_use sync_panic; do
    cat > "$tmp_dir/bad_sync.baf" <<EOF
import "sync"
fn main() void { $sync_use }
EOF
    if sync_out="$("$BAF_BIN" run "$tmp_dir/bad_sync.baf" 2>&1)" || [[ "$sync_out" != *"panic: $sync_panic"* ]]; then
        echo "FAIL sync misuse '$sync_use': $sync_out"
        exit 1
    fi
done <<'EOF'
var m sync.Mutex; m.unlock()|sync: unlock of unlocked mutex
var rw sync.RWMutex; rw.unlock()|sync: unlock of unlocked rwmutex
var rw sync.RWMutex; rw.rlock(); rw.unlock()|sync: unlock of unlocked rwmutex
var rw sync.RWMutex; rw.runlock()|sync: runlock of unlocked rwmutex
var wg sync.WaitGroup; wg.done()|sync: negative WaitGroup counter
EOF
echo "PASS misuse of sync panics"

# Verify self-contained portable layout (bin/baf + share/baf/std/) with no env vars or PATH linker
mkdir -p "$tmp_dir/portable/bin" "$tmp_dir/portable/share/baf"
cp "$BAF_BIN" "$tmp_dir/portable/bin/baf"
chmod +x "$tmp_dir/portable/bin/baf"
cp -R "$STD_DIR" "$tmp_dir/portable/share/baf/std"

cat > "$tmp_dir/portable.baf" <<'EOF'
import "fmt"

type Item struct {
    name str
    val  i64
}

fn main() void {
    items := []Item{Item{name: "alpha", val: 10}, Item{name: "beta", val: 20}}
    m := make(map[str]i64)
    for _, it := range items {
        m[it.name] = it.val
    }
    v, ok := m["beta"]
    fmt.printf("portable=%s,%d,%t\n", items[0].name, v, ok)
}
EOF

for pmode in "debug" "optimized"; do
    pout_bin="$tmp_dir/portable_out_${pmode}"
    env -i PATH="" "$tmp_dir/portable/bin/baf" build "$tmp_dir/portable.baf" "--$pmode" -o "$pout_bin"
    pout_txt="$("$pout_bin")"
    if [[ "$pout_txt" != "portable=alpha,20,true" ]]; then
        echo "FAIL portable ($pmode): got '$pout_txt'"
        exit 1
    fi
    if ldd "$pout_bin" >/dev/null 2>&1; then
        echo "FAIL portable ($pmode): expected static zero-libc ELF"
        exit 1
    fi
done
echo "PASS portable zero-env empty-PATH build & run (debug + optimized)"

# Verify ServeMux method helpers and nil handler return errors cleanly (without panicking)
cat > "$tmp_dir/mux_err_invalid.baf" <<'EOF'
import "net/http"
fn main() error {
    mux := http.new_serve_mux()
    try mux.get("POST /x", (w, r) => {})
    return nil
}
EOF
cat > "$tmp_dir/mux_err_dup.baf" <<'EOF'
import "net/http"
fn main() error {
    mux := http.new_serve_mux()
    try mux.get("/dup", (w, r) => {})
    try mux.get("/dup", (w, r) => {})
    return nil
}
EOF
cat > "$tmp_dir/http_nil_handler.baf" <<'EOF'
import "net/http"
fn main() error {
    return http.listen_and_serve("127.0.0.1:0", nil)
}
EOF
for err_case in mux_err_invalid mux_err_dup http_nil_handler; do
    set +e
    err_out="$("$BAF_BIN" run "$tmp_dir/${err_case}.baf" 2>&1)"
    err_rc=$?
    set -e
    if [[ $err_rc -eq 0 ]] || [[ "$err_out" != *"http:"* ]] || [[ "$err_out" == *"panic:"* ]]; then
        echo "FAIL ${err_case}.baf did not return expected error (rc=$err_rc): $err_out"
        exit 1
    fi
done
echo "PASS ServeMux method helper and nil handler error checks"

# Verify builtin panic outputs for str, error, nil, and numeric values
cat > "$tmp_dir/panic_str.baf" <<'EOF'
fn main() void { panic("kaboom") }
EOF
cat > "$tmp_dir/panic_err.baf" <<'EOF'
import "errors"
fn main() void {
    e := errors.new("bad input")
    panic(e)
}
EOF
cat > "$tmp_dir/panic_nil.baf" <<'EOF'
fn main() void { panic(nil) }
EOF
cat > "$tmp_dir/panic_num.baf" <<'EOF'
fn main() void { panic(42) }
EOF
verify_panic() {
    local name="$1"
    local expected="$2"
    set +e
    local out
    out="$("$BAF_BIN" run "$tmp_dir/${name}.baf" 2>&1)"
    local rc=$?
    set -e
    if [[ $rc -eq 0 ]] || [[ "$out" != *"$expected"* ]]; then
        echo "FAIL ${name}.baf did not panic with '$expected' (rc=$rc): $out"
        exit 1
    fi
}
verify_panic panic_str "panic: kaboom"
verify_panic panic_err "panic: bad input"
verify_panic panic_nil "panic: nil"
verify_panic panic_num "panic: 42"
echo "PASS builtin panic stderr checks"

# Verify runtime nil-pointer dereference, div/mod-by-zero, and shift-width guards
cat > "$tmp_dir/nil_deref_read.baf" <<'EOF'
fn read_ptr(p *i64) i64 { return *p }
fn main() void {
    var p *i64 = nil
    _ = read_ptr(p)
}
EOF
cat > "$tmp_dir/nil_deref_write.baf" <<'EOF'
fn write_ptr(p *i64) void { *p = 1 }
fn main() void {
    var p *i64 = nil
    write_ptr(p)
}
EOF
cat > "$tmp_dir/nil_deref_field.baf" <<'EOF'
type Box struct { x i64 }
fn get_x(b *Box) i64 { return b.x }
fn main() void {
    var b *Box = nil
    _ = get_x(b)
}
EOF
cat > "$tmp_dir/nil_deref_field_write.baf" <<'EOF'
type Box struct { x i64 }
fn set_x(b *Box) void { b.x = 5 }
fn main() void {
    var b *Box = nil
    set_x(b)
}
EOF
cat > "$tmp_dir/nil_deref_method.baf" <<'EOF'
type Box struct { x i64 }
fn (b Box) get_x() i64 { return b.x }
fn call_val(b *Box) i64 { return b.get_x() }
fn main() void {
    var b *Box = nil
    _ = call_val(b)
}
EOF
cat > "$tmp_dir/div_zero_signed.baf" <<'EOF'
fn div(a i64, b i64) i64 { return a / b }
fn main() void { _ = div(10, 0) }
EOF
cat > "$tmp_dir/mod_zero_unsigned.baf" <<'EOF'
fn rem(a u64, b u64) u64 { return a % b }
fn main() void { _ = rem(u64(10), u64(0)) }
EOF
cat > "$tmp_dir/div_assign_zero.baf" <<'EOF'
fn div_eq(a i64, b i64) i64 {
    a /= b
    return a
}
fn main() void { _ = div_eq(10, 0) }
EOF
cat > "$tmp_dir/neg_shift_l.baf" <<'EOF'
fn shl(a i64, b i64) i64 { return a << b }
fn main() void { _ = shl(1, -1) }
EOF
cat > "$tmp_dir/neg_shift_r.baf" <<'EOF'
fn shr(a i64, b i64) i64 { return a >> b }
fn main() void { _ = shr(1, -1) }
EOF
for flag in "" "--optimized"; do
    for name in nil_deref_read nil_deref_write nil_deref_field nil_deref_field_write nil_deref_method; do
        set +e
        out="$("$BAF_BIN" run "$tmp_dir/${name}.baf" ${flag:+$flag} 2>&1)"
        rc=$?
        set -e
        if [[ $rc -eq 0 ]] || [[ "$out" != *"panic: nil pointer dereference"* ]]; then
            echo "FAIL ${name}.baf (${flag:-debug}) did not panic with nil pointer dereference (rc=$rc): $out"
            exit 1
        fi
    done
    for name in div_zero_signed mod_zero_unsigned div_assign_zero; do
        set +e
        out="$("$BAF_BIN" run "$tmp_dir/${name}.baf" ${flag:+$flag} 2>&1)"
        rc=$?
        set -e
        if [[ $rc -eq 0 ]] || [[ "$out" != *"panic: integer divide by zero"* ]]; then
            echo "FAIL ${name}.baf (${flag:-debug}) did not panic with integer divide by zero (rc=$rc): $out"
            exit 1
        fi
    done
    for name in neg_shift_l neg_shift_r; do
        set +e
        out="$("$BAF_BIN" run "$tmp_dir/${name}.baf" ${flag:+$flag} 2>&1)"
        rc=$?
        set -e
        if [[ $rc -eq 0 ]] || [[ "$out" != *"panic: negative shift amount"* ]]; then
            echo "FAIL ${name}.baf (${flag:-debug}) did not panic with negative shift amount (rc=$rc): $out"
            exit 1
        fi
    done
done
cat > "$tmp_dir/any_uncomparable.baf" <<'EOF'
fn main() void {
    a := any([]i64{1, 2})
    b := any([]i64{1, 2})
    _ = a == b
}
EOF
for flag in "" "--optimized"; do
    set +e
    out="$("$BAF_BIN" run "$tmp_dir/any_uncomparable.baf" ${flag:+$flag} 2>&1)"
    rc=$?
    set -e
    if [[ $rc -eq 0 ]] || [[ "$out" != *"panic: runtime error: comparing uncomparable type []i64"* ]]; then
        echo "FAIL any_uncomparable.baf (${flag:-debug}) did not panic as expected (rc=$rc): $out"
        exit 1
    fi
done
cat > "$tmp_dir/guarded_ub_ops.baf" <<'EOF'
import "fmt"

fn sdiv(a i64, b i64) i64 { return a / b }
fn srem(a i64, b i64) i64 { return a % b }
fn shl_i(a i64, b i64) i64 { return a << b }
fn shr_i(a i64, b i64) i64 { return a >> b }
fn shl_u(a u64, b u64) u64 { return a << b }
fn shr_u(a u64, b u64) u64 { return a >> b }
fn shl_u8(a u8, b u8) u8 { return a << b }
fn main() void {
    min_i64 := i64(-9223372036854775807) - i64(1)
    fmt.printf("%d\n", sdiv(min_i64, -1))
    fmt.printf("%d\n", srem(min_i64, -1))
    fmt.printf("%d\n", shl_i(1, 64))
    fmt.printf("%d\n", shr_i(8, 64))
    fmt.printf("%d\n", shr_i(-8, 64))
    fmt.printf("%d\n", i64(shl_u(u64(1), u64(64))))
    fmt.printf("%d\n", i64(shr_u(u64(8), u64(64))))
    fmt.printf("%d\n", i64(shl_u8(u8(1), u8(8))))
}
EOF
GUARDED_EXPECTED=$'-9223372036854775808\n0\n0\n0\n-1\n0\n0\n0'
run_case "$tmp_dir/guarded_ub_ops.baf" "$GUARDED_EXPECTED" "" "debug"
run_case "$tmp_dir/guarded_ub_ops.baf" "$GUARDED_EXPECTED" "--optimized" "optimized"
echo "PASS runtime nil-ptr, div-zero, and shift-width safety checks"

# Verify try/catch/or negative checks
cat > "$tmp_dir/bad_try_ret.baf" <<'EOF'
fn f() error { return nil }
fn main() void { try f() }
EOF
cat > "$tmp_dir/bad_catch_no_err.baf" <<'EOF'
fn f() error { return nil }
fn main() void { f() catch { _ = err } }
EOF
cat > "$tmp_dir/bad_catch_nondiv.baf" <<'EOF'
fn f() (i64, error) { return 1, nil }
fn main() void { _ = f() catch err { _ = err } }
EOF
cat > "$tmp_dir/bad_or_on_err.baf" <<'EOF'
fn f() (i64, error) { return 1, nil }
fn main() void { _ = f() or { return } }
EOF
cat > "$tmp_dir/bad_or_err_fallback.baf" <<'EOF'
fn f() (i64, error) { return 1, nil }
fn main() void { _ = f() or 0 }
EOF
cat > "$tmp_dir/bad_catch_on_bool.baf" <<'EOF'
fn f() (i64, bool) { return 1, false }
fn main() void { _ = f() catch e { return } }
EOF
cat > "$tmp_dir/bad_catch_on_ptr.baf" <<'EOF'
type Box struct { v i64 }
fn f() *Box { return nil }
fn main() void { _ = f() catch { return } }
EOF
cat > "$tmp_dir/bad_catch_fallback.baf" <<'EOF'
fn f() (i64, error) { return 1, nil }
fn main() void { _ = f() catch 0 }
EOF
for bad_to in bad_try_ret bad_catch_no_err bad_catch_nondiv bad_or_on_err bad_or_err_fallback bad_catch_on_bool bad_catch_on_ptr bad_catch_fallback; do
    if "$BAF_BIN" check "$tmp_dir/${bad_to}.baf" >/dev/null 2>&1; then
        echo "FAIL ${bad_to}.baf was unexpectedly accepted"
        exit 1
    fi
done
echo "PASS try/catch/or negative checks"

# Check unsaved source overrides with sibling files and a relative import.
editor_dir="$tmp_dir/editor"
mkdir -p "$editor_dir/dep"
cat > "$editor_dir/main.baf" <<'EOF'
import "baf_e2e/editor/dep"
fn main() void { _ = sibling() + dep.value() }
EOF
cat > "$editor_dir/sibling.baf" <<'EOF'
fn sibling() i64 { return 1 }
EOF
cat > "$editor_dir/dep/value.baf" <<'EOF'
pub fn value() i64 { return 2 }
EOF
if overlay_out="$(printf '{"%s":"%s"}' "$editor_dir/dep/value.baf" 'pub fn value() i64 { return true }\n' |
    "$BAF_BIN" check "$editor_dir/main.baf" --overlay 2>&1)"; then
    echo "FAIL check --overlay accepted an unsaved type error"
    exit 1
fi
if [[ "$overlay_out" != "$editor_dir/dep/value.baf":1:*"error:"* ]]; then
    echo "FAIL check --overlay reported the error at the wrong source: $overlay_out"
    exit 1
fi
printf '{}' | "$BAF_BIN" check "$editor_dir/main.baf" --overlay
printf '{}' | "$BAF_BIN" check "$E2E_DIR/arithmetic.baf" --overlay
echo "PASS editor overlays and standalone files"

# Escape hints use the current buffer and optimized stack promotion.
escape_source='fn escape() *i64 {
    value := i64(1)
    return &value
}
fn local() i64 {
    p := new(i64)
    return *p
}
fn map_use() void {
    m := make(map[str]i64)
    m["key"] = 1
}'
escaped_json="${escape_source//\\/\\\\}"
escaped_json="${escaped_json//\"/\\\"}"
escaped_json="${escaped_json//$'\n'/\\n}"
escape_out="$(printf '{"%s":"%s"}' "$editor_dir/main.baf" "$escaped_json" |
    "$BAF_BIN" check "$editor_dir/main.baf" --overlay --report-escapes 2>&1)"
if [[ "$escape_out" != *"$editor_dir/main.baf:2:"*"hint: variable 'value' escapes to heap"* ||
      "$escape_out" == *"$editor_dir/main.baf:6:"* ]]; then
    printf 'FAIL editor escape hints\n%s\n' "$escape_out"
    exit 1
fi
echo "PASS editor escape hints"

# Hover uses the unsaved callback, resolves parameter references, and reports its
# inferred signature even when a different expression has a type error.
hover_source='fn apply(f fn(a, b u64) u64) u64 { return f(2, 4) }
fn main() void {
    _ = apply((a, b) => a + b)
    _ = missing
}'
hover_out="$(printf '{"%s":"%s"}' "$editor_dir/main.baf" "${hover_source//$'\n'/\\n}" |
    "$BAF_BIN" check "$editor_dir/main.baf" --overlay --hover-info)"
for prefix in 'apply((' 'apply((a, ' 'apply((a, b) ' '=> ' '=> a + '; do
    before="${hover_source%%"$prefix"*}"
    start="$(("${#before}" + "${#prefix}"))"
    case "$prefix" in
        'apply((' | '=> ') token=a; signature='a u64' ;;
        'apply((a, b) ') token='=>'; signature='fn(u64, u64) u64' ;;
        *) token=b; signature='b u64' ;;
    esac
    hover_entry='{"end":'"$((start + ${#token}))"',"signatures":["'"$signature"'"],"start":'"$start"'}'
    if [[ "$hover_out" != *"$hover_entry"* ]]; then
        echo "FAIL hover at byte $start. Expected $hover_entry in $hover_out"
        exit 1
    fi
done
echo "PASS compiler-backed lambda hover"

# Verify standalone binary CLI args and environment capture via _start
"$BAF_BIN" build "$E2E_DIR/os_cli.baf" -o "$tmp_dir/os_cli_bin"
cli_out="$(BAF_CLI_ENV=ok "$tmp_dir/os_cli_bin" alpha beta)"
if [[ "$cli_out" != "args=3,alpha,beta,env=true,ok" ]]; then
    echo "FAIL os_cli_bin: expected 'args=3,alpha,beta,env=true,ok', got '$cli_out'"
    exit 1
fi
echo "PASS standalone os_cli args/env capture"

# Verify argument forwarding and configuration precedence with imported flag and env packages.
for profile in --debug --optimized; do
    cli_out="$(BAF_TEST_FLAG_PORT=7070 "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" -- -vp9000 dir -- --debug "")"
    if [[ "$cli_out" != "port=9000,verbose=true,args=3,dir|--debug|" ]]; then
        echo "FAIL ($profile) baf run argument forwarding: $cli_out"
        exit 1
    fi
    help_out="$(env -u BAF_TEST_FLAG_PORT "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" -- --help)"
    if [[ "$help_out" != *"Usage: serve [options] [directory]"* || "$help_out" != *"(default: 8080)"* ]]; then
        echo "FAIL ($profile) imported flag help: $help_out"
        exit 1
    fi
    env_out="$(BAF_TEST_FLAG_PORT=7070 "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" --)"
    if [[ "$env_out" != "port=7070,verbose=false,args=0," ]]; then
        echo "FAIL ($profile) imported env binding: $env_out"
        exit 1
    fi
    echo "PASS ($profile) baf run argument forwarding, flag help, and environment binding"
done
