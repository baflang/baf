#!/usr/bin/env python3
"""Run the official Autobahn WebSocket testsuite against Baf net/websocket."""

import argparse
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import time


ROOT = Path(__file__).resolve().parents[1]
IMAGE = "docker.io/crossbario/autobahn-testsuite@sha256:519915fb568b04c9383f70a1c405ae3ff44ab9e35835b085239c258b6fac3074"
BUILD = ROOT / "build/autobahn"
OK_BEHAVIORS = {"OK", "INFORMATIONAL", "NON-STRICT"}


def wait_port(host, port, timeout=15.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.1)
    raise RuntimeError(f"timed out waiting for {host}:{port}")


def summarize(report_dir, strict=True):
    index = report_dir / "index.json"
    if not index.exists():
        raise RuntimeError(f"missing Autobahn report {index}")
    data = json.loads(index.read_text())
    if not data:
        raise RuntimeError(f"empty Autobahn report {index}")
    failures = []
    for agent, cases in sorted(data.items()):
        counts = {}
        for case_id, info in sorted(cases.items()):
            behavior = info.get("behavior", "MISSING")
            behavior_close = info.get("behaviorClose", "OK")
            counts[behavior] = counts.get(behavior, 0) + 1
            bad_behavior = behavior not in ({"OK", "INFORMATIONAL"} if strict else OK_BEHAVIORS)
            bad_close = behavior_close not in ({"OK", "INFORMATIONAL"} if strict else OK_BEHAVIORS)
            if bad_behavior or bad_close:
                failures.append((agent, case_id, behavior, behavior_close))
        summary = ", ".join(f"{v} {k}" for k, v in sorted(counts.items()))
        print(f"  {agent}: {len(cases)} cases ({summary})")
    if failures:
        print(f"Failures ({len(failures)}; showing up to 40):")
        for agent, case_id, behavior, behavior_close in failures[:40]:
            print(f"  [{agent}] {case_id}: behavior={behavior}, close={behavior_close}")
        return False
    return True


def run_server_suite(binary, cases, exclude_cases, compression, strict, port):
    out_dir = BUILD / f"server-{compression}"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    reports = out_dir / "reports"
    reports.mkdir(parents=True, exist_ok=True)
    spec = {
        "outdir": "/work/reports",
        "servers": [{
            "agent": f"baf-websocket-{compression}",
            "url": f"ws://127.0.0.1:{port}",
        }],
        "cases": cases,
        "exclude-cases": exclude_cases,
        "exclude-agent-cases": {},
    }
    spec_path = out_dir / "fuzzingclient.json"
    spec_path.write_text(json.dumps(spec, indent=2))

    server_log = out_dir / "server.log"
    print(f"Running Autobahn fuzzingclient (server mode, compression={compression})...", flush=True)
    with server_log.open("w") as slog:
        proc = subprocess.Popen(
            [str(binary), "--mode", "server", "--addr", f"127.0.0.1:{port}", "--compression", compression],
            stdout=slog, stderr=subprocess.STDOUT,
        )
        try:
            wait_port("127.0.0.1", port)
            subprocess.run(
                [
                    "podman", "run", "--rm", "--network=host",
                    "-v", f"{out_dir}:/work:Z",
                    IMAGE, "wstest", "-m", "fuzzingclient", "-s", "/work/fuzzingclient.json",
                ],
                check=True,
                stdout=(out_dir / "wstest.log").open("w"),
                stderr=subprocess.STDOUT,
            )
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return summarize(reports, strict=strict)


def run_client_suite(binary, cases, exclude_cases, compression, strict, port):
    out_dir = BUILD / f"client-{compression}"
    if out_dir.exists():
        shutil.rmtree(out_dir)
    reports = out_dir / "reports"
    reports.mkdir(parents=True, exist_ok=True)
    spec = {
        "url": f"ws://127.0.0.1:{port}",
        "outdir": "/work/reports",
        "cases": cases,
        "exclude-cases": exclude_cases,
        "webport": 0,
    }
    spec_path = out_dir / "fuzzingserver.json"
    spec_path.write_text(json.dumps(spec, indent=2))

    print(f"Running Autobahn fuzzingserver (client mode, compression={compression})...", flush=True)
    wstest_log = out_dir / "wstest.log"
    with wstest_log.open("w") as wlog:
        proc = subprocess.Popen(
            [
                "podman", "run", "--rm", "--network=host",
                "-v", f"{out_dir}:/work:Z",
                IMAGE, "wstest", "-m", "fuzzingserver", "-s", "/work/fuzzingserver.json",
            ],
            stdout=wlog, stderr=subprocess.STDOUT,
        )
        try:
            wait_port("127.0.0.1", port, timeout=20.0)
            subprocess.run(
                [
                    str(binary), "--mode", "client",
                    "--url", f"ws://127.0.0.1:{port}",
                    "--agent", f"baf-websocket-client-{compression}",
                    "--compression", compression,
                ],
                check=True,
                stdout=(out_dir / "client.log").open("w"),
                stderr=subprocess.STDOUT,
            )
            time.sleep(0.5)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return summarize(reports, strict=strict)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baf", type=Path, default=ROOT / "build/compiler/baf")
    parser.add_argument("--mode", choices=["both", "server", "client"], default="both")
    parser.add_argument("--compression", choices=["context_takeover", "no_context_takeover", "none"], default="context_takeover")
    parser.add_argument("--cases", nargs="*", default=["*"])
    parser.add_argument("--exclude-cases", nargs="*", default=[])
    parser.add_argument("--allow-non-strict", action="store_true")
    parser.add_argument("--server-port", type=int, default=9001)
    parser.add_argument("--client-port", type=int, default=9002)
    args = parser.parse_args()

    BUILD.mkdir(parents=True, exist_ok=True)
    binary = BUILD / "autobahn_echo"
    env = dict(**__import__("os").environ, BAF_STD_DIR=str(ROOT / "std"))
    subprocess.run(
        [str(args.baf.resolve()), "build", "--optimized", "tools/autobahn_echo", "-o", str(binary)],
        cwd=ROOT, env=env, check=True,
    )

    ok = True
    strict = not args.allow_non_strict
    if args.mode in ("both", "server"):
        ok = run_server_suite(binary, args.cases, args.exclude_cases, args.compression, strict, args.server_port) and ok
    if args.mode in ("both", "client"):
        ok = run_client_suite(binary, args.cases, args.exclude_cases, args.compression, strict, args.client_port) and ok
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
