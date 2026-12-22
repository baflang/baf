#!/usr/bin/env bash
# Networking that needs more than a std test: the DNS stub resolver in a program without tasks, and ServeMux errors.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

# The DNS stub resolver in a program that never spawns a task, where its
# sockets block in the kernel and ppoll bounds its waits. A user and network
# namespace provides 127.0.0.1:53 for a fake server and a private
# resolv.conf; hosts without unprivileged namespaces skip the check.
if command -v unshare >/dev/null 2>&1 && command -v ip >/dev/null 2>&1 &&
    unshare -rmn true 2>/dev/null; then
    dns_dir="$(mktemp -d /tmp/baf_dns_XXXXXX)"
    "$BAF_BIN" build -o "$dns_dir/server" "$E2E_DIR/dns_stub/server.baf"
    "$BAF_BIN" build -o "$dns_dir/client" "$E2E_DIR/dns_stub/client.baf"
    printf 'nameserver 127.0.0.1\nsearch search.test\noptions timeout:1 attempts:1\n' > "$dns_dir/resolv.conf"
    printf '127.0.0.1 localhost\n' > "$dns_dir/hosts"
    dns_out="$(cd "$dns_dir" && unshare -rmn sh -c '
        ip link set lo up &&
        mount --bind resolv.conf /etc/resolv.conf &&
        mount --bind hosts /etc/hosts || exit 1
        ./server > ready &
        server=$!
        for i in $(seq 50); do
            grep -q ready ready 2>/dev/null && break
            sleep 0.1
        done
        ./client
        kill $server
    ' 2>&1)"
    rm -rf "$dns_dir"
    dns_expected='host.test: 192.0.2.1 2001:db8::1
HOST.test.: 192.0.2.1 2001:db8::1
big.test: 50 addresses, last 10.0.0.49
www: 192.0.2.5
missing.test: not found
quiet.test: timeout, waited 1-3 s
dial_udp udp6: net: dial host.test:53: network is unreachable (errno 101)
dial tcp4: net: dial 192.0.2.1:1: network is unreachable (errno 101)'
    if [[ "$dns_out" != "$dns_expected" ]]; then
        echo "FAIL DNS stub resolver without tasks:"
        echo "--- expected ---"
        printf '%s\n' "$dns_expected"
        echo "--- got ---"
        printf '%s\n' "$dns_out"
        exit 1
    fi
    echo "PASS DNS stub resolver without tasks"
else
    echo "SKIP DNS stub resolver without tasks: no unprivileged namespaces"
fi

# Deadlines and the HTTP client's timeouts in a program that never spawns a
# task, against a server that accepts connections and stays silent.
silent_dir="$(mktemp -d /tmp/baf_silent_XXXXXX)"
cat > "$silent_dir/server.baf" <<'EOF'
import (
    "fmt"
    "net"
)
fn main() error {
    listener := try net.listen("tcp", "127.0.0.1:0")
    fmt.println(listener.addr().string())
    var conns []net.Conn
    for {
        conns = append(conns, try listener.accept())
    }
    return nil
}
EOF
cat > "$silent_dir/client.baf" <<'EOF'
import (
    "errors"
    "fmt"
    "net/http"
    "os"
    "strings"
    "task"
    "time"
)
fn check(name str, client *http.Client, url str, phase str) void {
    start := time.monotonic_now()
    _, err := client.get(url)
    waited := time.monotonic_now() - start
    if err != nil && errors.is(err, task.err_deadline_exceeded()) && strings.contains(err.error(), phase) &&
        waited >= time.milliseconds(90).ns && waited < time.seconds(3).ns {
        fmt.println(name + ": timed out")
    } else {
        fmt.println(name + ": wrong result")
    }
}
fn main() void {
    addr := os.args()[1]
    short := time.milliseconds(100)
    check("total", &http.Client{timeout: short}, "http://" + addr + "/", "")
    check("header", &http.Client{response_header_timeout: short}, "http://" + addr + "/", "response header")
    check("handshake", &http.Client{tls_handshake_timeout: short}, "https://" + addr + "/", "TLS handshake")
    err := task.with_timeout(short, (s task.Scope) error => {
        return task.sleep(time.seconds(5))
    })
    if errors.is(err, task.err_deadline_exceeded()) {
        fmt.println("sleep: timed out")
    }
}
EOF
"$BAF_BIN" build -o "$silent_dir/server" "$silent_dir/server.baf"
"$BAF_BIN" build -o "$silent_dir/client" "$silent_dir/client.baf"
"$silent_dir/server" > "$silent_dir/addr" &
silent_pid=$!
for _ in $(seq 50); do
    [[ -s "$silent_dir/addr" ]] && break
    sleep 0.1
done
silent_out="$(timeout 20 "$silent_dir/client" "$(cat "$silent_dir/addr")" 2>&1 || true)"
kill "$silent_pid"
wait "$silent_pid" 2>/dev/null || true
rm -rf "$silent_dir"
silent_expected='total: timed out
header: timed out
handshake: timed out
sleep: timed out'
if [[ "$silent_out" != "$silent_expected" ]]; then
    echo "FAIL HTTP client timeouts without tasks:"
    printf '%s\n' "$silent_out"
    exit 1
fi
echo "PASS HTTP client timeouts without tasks"

enter_project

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
