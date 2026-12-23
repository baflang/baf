#!/usr/bin/env bash
# What baf build produces: profiles, IR, escape reports, stripping, static binaries, the task runtime only when needed, and std/hint.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

# Verify --emit-ir emits the requested debug profile.
ir_out="$("$BAF_BIN" build "$E2E_DIR/fibonacci.baf" --debug --emit-ir)"
if [[ "$ir_out" != *baf_fn_p[0-9]*_fib_rec* ]]; then
    echo "FAIL --emit-ir did not contain fib_rec"
    exit 1
fi
echo "PASS --emit-ir"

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

enter_project

# Verify build defaults to optimized and accepts an explicit debug profile.
"$BAF_BIN" build "$E2E_DIR/gc_optimization.baf" --report-escapes -o "$tmp_dir/build_optimized" 2> "$tmp_dir/optimized_escapes"
"$BAF_BIN" build "$E2E_DIR/gc_optimization.baf" --debug --report-escapes -o "$tmp_dir/build_debug" 2> "$tmp_dir/debug_escapes"
if [[ "$("$tmp_dir/build_optimized")" != "$(< "$E2E_DIR/gc_optimization.optimized.out")" ||
      "$("$tmp_dir/build_debug")" != "$(< "$E2E_DIR/gc_optimization.debug.out")" ]]; then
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

# Only a spawn that can run starts the task runtime: importing task, or os,
# which imports it, does not.
if command -v objdump >/dev/null 2>&1; then
    # x86-64 calls with call, aarch64 with bl.
    task_init_calls() { objdump -d "$1" | grep -cE '(call|bl)[[:space:]].*<baf_task_init>' || true; }
    cat > "$tmp_dir/import_task.baf" <<'EOF'
import (
	"os"
	"task"
)

fn unused(s task.Scope) void {
	s.spawn(() error => { return nil })
}

fn main() void {
	_ = os.getenv("HOME")
	_ = task.canceled()
}
EOF
    cat > "$tmp_dir/spawn_task.baf" <<'EOF'
import "task"

fn main() error {
	return task.scope((s task.Scope) error => {
		s.spawn(() error => { return nil })
		return nil
	})
}
EOF
    "$BAF_BIN" build "$tmp_dir/import_task.baf" -o "$tmp_dir/import_task"
    "$BAF_BIN" build "$tmp_dir/spawn_task.baf" -o "$tmp_dir/spawn_task"
    if [[ "$(task_init_calls "$tmp_dir/import_task")" != 0 ]]; then
        echo "FAIL a program that cannot spawn starts the task runtime"
        exit 1
    fi
    if [[ "$(task_init_calls "$tmp_dir/spawn_task")" == 0 ]]; then
        echo "FAIL a program that spawns does not start the task runtime"
        exit 1
    fi
    "$tmp_dir/import_task"
    "$tmp_dir/spawn_task"
    echo "PASS task runtime only for reachable spawns"
fi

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

# A function pushes its GC frame only on the path that can collect: here, once
# the check that cannot has failed.
cat > "$tmp_dir/frame_sinking.baf" <<'EOF'
import "unsafe"

type Box struct {
    state i32
}

@unsafe.NoEscape{}
extern fn baf_task_can_spin() bool
extern fn baf_task_sem_acquire(b *Box, lifo bool) void

var box Box

fn main() void {
    b := &box
    if baf_task_can_spin() {
        return
    }
    baf_task_sem_acquire(b, false)
}
EOF
"$BAF_BIN" build "$tmp_dir/frame_sinking.baf" --optimized --emit-ir > "$tmp_dir/frame_sinking.ll"
ir_line() { grep -nE "$1" "$tmp_dir/frame_sinking.ll" | head -1 | cut -d: -f1; }
check_line="$(ir_line 'call i1 @baf_task_can_spin')"
push_line="$(ir_line 'store ptr %gc.frame, ptr @baf_gc_top')"
slow_line="$(ir_line 'call void @baf_task_sem_acquire')"
if [[ -z "$check_line" || -z "$push_line" || -z "$slow_line" ]] ||
   ! (( check_line < push_line && push_line < slow_line )); then
    echo "FAIL GC frame push at line '$push_line', between '$check_line' and '$slow_line' expected"
    exit 1
fi
echo "PASS GC frame sinking"

# Constant-time masks stay opaque and explicit secret clearing survives dead
# store elimination. A clear of local storage may still be stack promoted.
secret_dir="$tmp_dir/secrets"
mkdir -p "$secret_dir"
cat > "$secret_dir/main.baf" <<'BAF'
import (
    "crypto/subtle"
    "fmt"
    "hint"
    "os"
)

@hint.NoInline{}
fn wipe_dead(input []u8) u8 {
    var secret [32]u8
    _ = copy(secret[:], input)
    result := secret[0]
    subtle.clear(secret[:])
    return result
}

fn main() void {
    fmt.printf("%d %d\n", wipe_dead([]u8(os.args()[1])), subtle.mask(u64(len(os.args()) & 1)))
}
BAF
for profile in debug optimized; do
    secret_ir="$("$BAF_BIN" build "$secret_dir/main.baf" --"$profile" --emit-ir)"
    if ! grep -Eq 'call void @llvm.memset.*i1 true' <<< "$secret_ir" ||
        ! grep -Eq 'asm "", "=r,0"' <<< "$secret_ir"; then
        echo "FAIL $profile lost secret clearing or opaque mask"
        exit 1
    fi
done
"$BAF_BIN" build "$secret_dir/main.baf" -O --report-escapes -o "$secret_dir/wipe" 2> "$secret_dir/escapes"
if [[ "$("$secret_dir/wipe" a)" != '97 0' ]] || grep -q "variable 'secret' escapes" "$secret_dir/escapes"; then
    echo 'FAIL secret wipe or stack promotion'
    cat "$secret_dir/escapes"
    exit 1
fi
echo 'PASS constant-time mask and secret wipe'

# Target CPU selection: baf build defaults to generic, --cpu overrides it, and invalid names fail cleanly.
cpu_dir="$tmp_dir/cpu"
mkdir -p "$cpu_dir"
cat > "$cpu_dir/main.baf" <<'BAF'
import (
    "fmt"
    "os"
)

fn sum(xs []i64) i64 {
    var total i64 = 0
    for i := 0; i < len(xs); i++ {
        total += xs[i]
    }
    return total
}

fn main() void {
    n := len(os.args()) * 32
    xs := make([]i64, n)
    for i := 0; i < n; i++ { xs[i] = i }
    fmt.printf("%d\n", sum(xs))
}
BAF
"$BAF_BIN" build "$cpu_dir/main.baf" -o "$cpu_dir/default"
"$BAF_BIN" build "$cpu_dir/main.baf" --cpu generic -o "$cpu_dir/generic"
"$BAF_BIN" build "$cpu_dir/main.baf" --cpu native -o "$cpu_dir/native"
if ! cmp -s "$cpu_dir/default" "$cpu_dir/generic" ||
    [[ "$("$cpu_dir/default")" != 496 ]] ||
    [[ "$("$cpu_dir/native")" != 496 ]]; then
    echo "FAIL --cpu default/generic/native mismatch"
    exit 1
fi
if [[ "$(uname -m)" == x86_64 ]]; then
    "$BAF_BIN" build "$cpu_dir/main.baf" --cpu x86-64-v3 -o "$cpu_dir/v3"
    if [[ "$("$cpu_dir/v3")" != 496 ]]; then
        echo "FAIL --cpu x86-64-v3 runtime output"
        exit 1
    fi
    if command -v objdump >/dev/null 2>&1; then
        generic_ymm="$(objdump -d "$cpu_dir/generic" | grep -c '%ymm' || true)"
        v3_ymm="$(objdump -d "$cpu_dir/v3" | grep -c '%ymm' || true)"
        if [[ "$generic_ymm" != 0 || "$v3_ymm" == 0 ]]; then
            echo "FAIL --cpu generic/x86-64-v3 vector instruction check (generic=$generic_ymm v3=$v3_ymm)"
            exit 1
        fi
    fi
fi
cpu_err="$("$BAF_BIN" build "$cpu_dir/main.baf" --cpu nonexistent-cpu -o "$cpu_dir/bad" 2>&1 || true)"
if [[ "$cpu_err" != *"unknown target CPU 'nonexistent-cpu'"* ]]; then
    echo "FAIL unexpected error for invalid --cpu: $cpu_err"
    exit 1
fi
if "$BAF_BIN" build "$cpu_dir/main.baf" --cpu >/dev/null 2>&1 ||
    "$BAF_BIN" build "$cpu_dir/main.baf" --cpu "" >/dev/null 2>&1; then
    echo "FAIL accepted missing or empty --cpu"
    exit 1
fi
echo 'PASS --cpu target selection'
