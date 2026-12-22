#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BAF_BIN="${BAF_BIN:-$REPO_ROOT/build/compiler/baf}"
BUILD_DIR="$REPO_ROOT/build/ws-bench"
mkdir -p "$BUILD_DIR"

export BAF_STD_DIR="${BAF_STD_DIR:-$REPO_ROOT/std}"
if [[ -z "${BAF_RUNTIME_LIB:-}" && -f "$REPO_ROOT/build/runtime/libbaf_runtime.a" ]]; then
    export BAF_RUNTIME_LIB="$REPO_ROOT/build/runtime/libbaf_runtime.a"
fi

echo "Building Baf server, Go coder/websocket server, and load generator..."
"$BAF_BIN" build --optimized "$SCRIPT_DIR/main.baf" -o "$BUILD_DIR/ws_baf"
(cd "$SCRIPT_DIR" && go build -o "$BUILD_DIR/ws_go" ./main.go)
(cd "$SCRIPT_DIR" && go build -o "$BUILD_DIR/ws_load" ./load/main.go)

python3 - "$BUILD_DIR" <<'PYEOF'
import json
import os
import resource
import subprocess
import sys
import time
from pathlib import Path

build_dir = Path(sys.argv[1])
cases = [
    ("echo", 64, 16, "4s", False),
    ("echo", 4096, 16, "4s", False),
    ("echo", 65536, 16, "4s", False),
    ("echo", 1048576, 4, "4s", False),
    ("echo", 64, 1024, "4s", False),
    ("upgrade", 64, 16, "3s", False),
    ("compressed", 4096, 4, "4s", True),
]

cpus = sorted(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else []
if len(cpus) >= 2:
    half = min(4, len(cpus) // 2)
    server_cpus = cpus[:half]
    client_cpus = cpus[half:half + min(4, len(cpus) - half)]
else:
    server_cpus = []
    client_cpus = []

def pin(cpuset):
    if not cpuset:
        return None
    def _fn():
        os.sched_setaffinity(0, cpuset)
    return _fn

def peak_rss_mib(pid):
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmHWM:"):
                return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return 0.0

print(f"CPU split: server={server_cpus or 'unpinned'}, client={client_cpus or 'unpinned'}")
print()
print(f"{'Case':<26} {'Lang':<5} {'ops/s':>12} {'MB/s':>10} {'p50 (us)':>10} {'p99.9 (us)':>12} {'Peak RSS':>10}")
print("-" * 91)

for mode, size, clients, duration, compress in cases:
    label = f"{mode} {size}B x{clients}"
    results = {}
    for lang, exe in [("Baf", build_dir / "ws_baf"), ("Go", build_dir / "ws_go")]:
        cmd = [str(exe)]
        if compress:
            cmd.append("--compress")
        env = dict(os.environ)
        if lang == "Go" and server_cpus:
            env["GOMAXPROCS"] = str(len(server_cpus))
        srv = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            preexec_fn=pin(server_cpus), env=env,
        )
        try:
            addr = srv.stdout.readline().strip()
            if not addr:
                raise RuntimeError(f"{lang} server failed: {srv.stderr.read()}")
            load_cmd = [
                str(build_dir / "ws_load"),
                "--addr", addr,
                "--mode", mode,
                "--size", str(size),
                "--clients", str(clients),
                "--duration", duration,
            ]
            cenv = dict(os.environ)
            if client_cpus:
                cenv["GOMAXPROCS"] = str(len(client_cpus))
            out = subprocess.check_output(load_cmd, text=True, preexec_fn=pin(client_cpus), env=cenv)
            data = json.loads(out.strip())
            rss = peak_rss_mib(srv.pid)
            results[lang] = (data, rss)
            print(
                f"{label:<26} {lang:<5} {data['ops_per_sec']:>12,.0f} "
                f"{data['mb_per_sec']:>10.1f} {data['p50_us']:>10.1f} "
                f"{data['p999_us']:>12.1f} {rss:>8.1f} MiB"
            )
        finally:
            srv.terminate()
            try:
                srv.wait(timeout=5)
            except subprocess.TimeoutExpired:
                srv.kill()
                srv.wait()
    baf_ops = results["Baf"][0]["ops_per_sec"]
    go_ops = results["Go"][0]["ops_per_sec"]
    ratio = baf_ops / go_ops if go_ops > 0 else 0
    print(f"  -> Baf/Go throughput ratio: {ratio:.2f}x")
    print()
PYEOF
