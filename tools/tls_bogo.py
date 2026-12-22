#!/usr/bin/env python3
"""Build the native TLS shim and run a pinned BoringSSL BoGo corpus."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

from conformance import check_outcomes, read_baseline


ROOT = Path(__file__).resolve().parents[1]
MODULE = "boringssl.googlesource.com/boringssl.git"
VERSION = "v0.0.0-20260209204302-2a7ca5404e13"
SUM = "h1:5nTkKa7uufOW0Ktjz/b+M/w0iCIO3Sycl3f30bwAz1U="
BUILD = ROOT / "build/bogo"
# Many TLS 1.3 cases do not name the version, so run the whole corpus and let
# the configuration exclude the others.
DEFAULT_PATTERNS = ["*"]


def expected_outcomes(baseline):
    entries = [(name, "PASS") for name in baseline["passed"]]
    for reason, names in baseline["skipped"].items():
        if not names or not reason.strip():
            raise ValueError("BoGo skipped cases must have a reason")
        entries.extend((name, "SKIP") for name in names)
    expected = dict(entries)
    if not expected or len(expected) != len(entries) or any(not name for name in expected):
        raise ValueError("BoGo baseline contains missing or duplicate test names")
    return expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("patterns", nargs="*", default=DEFAULT_PATTERNS,
                        help="BoGo test name globs (default: the whole corpus)")
    parser.add_argument("--baf", type=Path, default=ROOT / "build/compiler/baf")
    parser.add_argument("--report", type=Path, default=BUILD / "results.json")
    parser.add_argument("--workers", type=int, default=8)
    parser.add_argument("--loose-errors", action="store_true",
                        help="diagnostic run without checking mapped shim error reasons")
    parser.add_argument("--include-disabled", action="store_true")
    parser.add_argument("--baseline", type=Path,
                        help="check every outcome against a pinned full-corpus baseline")
    args = parser.parse_args()
    if args.workers < 1:
        parser.error("--workers must be positive")

    expected = None
    if args.baseline:
        if args.patterns != DEFAULT_PATTERNS or args.loose_errors or args.include_disabled:
            parser.error("--baseline requires a full strict run with the default exclusions")
        expected = expected_outcomes(read_baseline(args.baseline, VERSION))

    report = args.report.resolve()
    if args.baseline and report == args.baseline.resolve():
        parser.error("--report must be a separate file from --baseline")
    report.parent.mkdir(parents=True, exist_ok=True)
    # Remove previous output before downloading or building the runner.
    report.unlink(missing_ok=True)
    log = report.with_name(report.name + ".log")
    log.unlink(missing_ok=True)

    BUILD.mkdir(parents=True, exist_ok=True)
    module = json.loads(subprocess.check_output(
        ["go", "mod", "download", "-json", f"{MODULE}@{VERSION}"], cwd=BUILD, text=True))
    if module.get("Sum") != SUM:
        raise ValueError("BoringSSL module checksum mismatch")
    source = Path(module["Dir"]) / "ssl/test/runner"
    runner, shim = BUILD / "runner", BUILD / "shim"
    subprocess.run(["go", "test", "-c", "-o", str(runner)], cwd=source, check=True)
    subprocess.run([str(args.baf.resolve()), "build", "-O", "tools/bogo_shim", "-o", str(shim)],
                   cwd=ROOT, check=True)

    command = [str(runner), "-test.run", "^TestAll$", "-test.timeout", "10m",
               "-shim-path", str(shim), "-shim-config", str(ROOT / "tools/bogo_config.json"),
               "-test", ";".join(args.patterns), "-num-workers", str(args.workers),
               "-allow-unimplemented", "-pipe", "-json-output", str(report)]
    if args.loose_errors:
        command.append("-loose-errors")
    if args.include_disabled:
        command.append("-include-disabled")
    print(f"BoGo {VERSION}; {'diagnostic' if args.loose_errors else 'strict'} error checking", flush=True)
    with log.open("w") as output:
        process = subprocess.run(command, cwd=source, stdout=output, stderr=subprocess.STDOUT)
    if not report.exists():
        raise RuntimeError(f"BoGo did not produce a report. See {log}")
    results = json.loads(report.read_text())
    counts = results["num_failures_by_type"]
    print(", ".join(f"{count} {status.lower()}" for status, count in sorted(counts.items())))
    failures = [name for name, result in results["tests"].items() if result["is_unexpected"]]
    if failures:
        print(f"Unexpected outcomes ({len(failures)}; showing up to 20):")
        for name in failures[:20]:
            print(f"  {name}")
    print(f"Full results: {report}\nRunner log: {log}")
    if not results["tests"] or results.get("interrupted"):
        return 1
    if expected is not None:
        actual = {name: result["actual"] for name, result in results["tests"].items()}
        if not check_outcomes(expected, actual):
            return 1
    return process.returncode or int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
