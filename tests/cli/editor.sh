#!/usr/bin/env bash
# Editor support: unsaved-buffer overlays, escape hints and hover.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

enter_project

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

# Local declarations and references use their resolved types, including in
# files with no lambdas. Imported names use the alias in the current file.
python3 - "$BAF_BIN" "$editor_dir/main.baf" <<'PY'
import json
import re
import subprocess
import sys

compiler, file = sys.argv[1:]

def check_hovers(source, expected):
    output = subprocess.check_output(
        [compiler, 'check', file, '--overlay', '--hover-info'],
        input=json.dumps({file: source}), text=True)
    hovers = {(item['start'], item['end']): item['signatures'] for item in json.loads(output)}
    for name, signatures in expected.items():
        matches = list(re.finditer(rb'\b' + name.encode() + rb'\b', source.encode()))
        assert matches, name
        for match in matches:
            assert hovers.get(match.span()) == signatures, (name, match.span(), hovers.get(match.span()))

check_hovers('''import logging "log"
import "os"
import web "net/http"
fn main() error {
    _ = "café"
    l := logging.json(os.stderr(), {add_source: true})
    defer l.flush()
    m := web.new_serve_mux()
    l.info("listening")
    return web.listen_and_serve(":8080", m)
}''', {'l': ['l *logging.Logger'], 'm': ['m *web.ServeMux']})

check_hovers('''import web "net/http"
fn logging(next web.Handler) web.Handler {
    return web.handler_func((w, r) => {
        verb := r.method
        _ = verb
        forward := () => next.serve_http(w, r)
        forward()
    })
}''', {
    'w': ['w web.ResponseWriter'], 'r': ['r *web.ServerRequest'], 'verb': ['verb str'],
    'forward': ['forward fn() void'],
})

check_hovers('''fn pair() (i64, str) { return 1, "hello" }
fn main() void {
    var value = u64(1)
    const amount = 2
    a, b := pair()
    data := map[str]u64{"hello": value}
    found, ok := data[b]
    for key, item := range data {
        _ = key
        _ = item
    }
    _ = a + amount
    _ = found
    _ = ok
}''', {'value': ['value u64'], 'amount': ['amount i64'], 'a': ['a i64'],
       'b': ['b str'], 'found': ['found u64'], 'ok': ['ok bool'],
       'key': ['key str'], 'item': ['item u64']})

check_hovers('''type Option<T> enum {
    none
    some(T)
}
fn identity<T>(x T) T {
    y := x
    return y
}
fn variadic(args ...str) void {}
fn main() void {
    option := Option<i64>.some(3)
    _ = identity(1)
    _ = identity("hello")
    callback := variadic
    callback("hello")
    switch option {
    case .none:
    case .some(payload):
        _ = payload
    }
}''', {'x': ['x i64', 'x str'], 'y': ['y i64', 'y str'], 'option': ['option Option<i64>'],
       'callback': ['callback fn(...str) void'], 'payload': ['payload i64']})
PY
echo "PASS compiler-backed local and imported lambda types"
