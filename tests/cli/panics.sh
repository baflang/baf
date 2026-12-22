#!/usr/bin/env bash
# Panic messages and stack traces, stack overflow, the exit status of a failing main, and the runtime safety checks.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

for mode in "debug" "optimized"; do
    flag=""
    if [[ "$mode" == "optimized" ]]; then
        flag="--optimized"
    fi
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
done

enter_project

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

# Verify push-iterator protocol panics in debug and optimized builds
cat > "$tmp_dir/iter_nil.baf" <<'EOF'
fn main() void {
    var s fn(fn(i64) bool) void = nil
    for range s {}
}
EOF
cat > "$tmp_dir/iter_after_false.baf" <<'EOF'
fn bad(yield fn(i64) bool) void {
    _ = yield(1)
    _ = yield(2)
}
fn main() void {
    for x := range bad {
        if x == 1 {
            break
        }
    }
}
EOF
cat > "$tmp_dir/iter_after_exit.baf" <<'EOF'
fn main() void {
    var saved fn(i64) bool
    for range (yield fn(i64) bool) void => {
        saved = yield
    } {}
    _ = saved(1)
}
EOF
cat > "$tmp_dir/iter_reentrant.baf" <<'EOF'
fn main() void {
    var saved fn(i64) bool
    for x := range (yield fn(i64) bool) void => {
        saved = yield
        _ = yield(1)
    } {
        if x == 1 {
            _ = saved(2)
        }
    }
}
EOF
for flag in "" "--optimized"; do
    while IFS='|' read -r name msg; do
        set +e
        out="$("$BAF_BIN" run "$tmp_dir/${name}.baf" ${flag:+$flag} 2>&1)"
        rc=$?
        set -e
        if [[ $rc -eq 0 ]] || [[ "$out" != *"panic: $msg"* ]]; then
            echo "FAIL ${name}.baf (${flag:-debug}) did not panic with '$msg' (rc=$rc): $out"
            exit 1
        fi
    done <<'ITER_PANICS'
iter_nil|range over nil function
iter_after_false|range function continued iteration after function for loop body returned false
iter_after_exit|range function continued iteration after loop exited
iter_reentrant|range function called yield while loop body was running
ITER_PANICS
done
echo "PASS push-iterator runtime panic checks"
