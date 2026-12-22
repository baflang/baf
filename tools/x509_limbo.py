#!/usr/bin/env python3
"""Run a pinned x509-limbo corpus against Baf's native X.509 verifier.

See tests/README.md for usage. The native harness receives the applicable
test cases as JSON lines and reports its validation verdicts independently
of the expected results. This driver compares and records those results.
"""

import argparse
from collections import Counter, defaultdict
from datetime import datetime, timezone
from fnmatch import fnmatchcase
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import urllib.request

from conformance import check_outcomes, read_baseline


ROOT = Path(__file__).resolve().parents[1]
REVISION = "5a527272010712a5f27ba70eaacb3cc3e72f30cd"
SHA256 = "5251fb2c621b3d3e46fb2ed618ee4a93097751479eb2d234306d487d99fac540"
URL = f"https://raw.githubusercontent.com/C2SP/x509-limbo/{REVISION}/limbo.json"
DEFAULT_VECTORS = ROOT / "build/x509-limbo/limbo.json"
DEFAULT_REPORT = ROOT / "build/x509-limbo/results.json"

KEY_USAGES = {
    name: 1 << bit
    for bit, name in enumerate((
        "digitalSignature", "contentCommitment", "keyEncipherment",
        "dataEncipherment", "keyAgreement", "keyCertSign", "cRLSign",
        "encipherOnly", "decipherOnly",
    ))
}
EXT_KEY_USAGES = {
    "anyExtendedKeyUsage": "2.5.29.37.0",
    "serverAuth": "1.3.6.1.5.5.7.3.1",
    "clientAuth": "1.3.6.1.5.5.7.3.2",
    "codeSigning": "1.3.6.1.5.5.7.3.3",
    "emailProtection": "1.3.6.1.5.5.7.3.4",
    "timeStamping": "1.3.6.1.5.5.7.3.8",
    "OCSPSigning": "1.3.6.1.5.5.7.3.9",
}


def load_vectors(path):
    if not path.exists():
        if path != DEFAULT_VECTORS:
            raise ValueError(f"vector file not found: {path}")
        print(f"Downloading x509-limbo {REVISION}", file=sys.stderr)
        with urllib.request.urlopen(URL, timeout=60) as response:
            data = response.read()
    else:
        data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError(f"x509-limbo checksum mismatch: {path}")
    if not path.exists():
        path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=path.parent) as directory:
            temporary = Path(directory) / path.name
            temporary.write_bytes(data)
            temporary.replace(path)
    suite = json.loads(data)
    if suite["version"] != 1:
        raise ValueError("unsupported x509-limbo schema version")
    return suite["testcases"]


def skip_reason(case):
    if case["crls"] or "has-crl" in case["features"]:
        return "CRL validation is unsupported"
    if case["signature_algorithms"]:
        return "configurable certificate signature algorithms are unsupported"
    if any(peer["kind"] != "RFC822" for peer in case["expected_peer_names"]):
        return "unsupported client certificate name kind"
    peer = case["expected_peer_name"]
    if peer and peer["kind"] not in ("DNS", "IP"):
        return "unsupported peer name kind"
    if any(usage not in KEY_USAGES for usage in case["key_usage"]):
        return "unsupported key usage"
    if any(usage not in EXT_KEY_USAGES for usage in case["extended_key_usage"]):
        return "unsupported extended key usage"
    if case["validation_kind"] not in ("SERVER", "CLIENT"):
        return "unsupported validation kind"
    return None


def native_case(case, fallback_time):
    when = datetime.fromisoformat(case["validation_time"]) if case["validation_time"] else fallback_time
    epoch = when.astimezone(timezone.utc) - datetime(1970, 1, 1, tzinfo=timezone.utc)
    peer = case["expected_peer_name"]
    usages = case["extended_key_usage"] or [
        "serverAuth" if case["validation_kind"] == "SERVER" else "clientAuth"
    ]
    return {
        "id": case["id"],
        "trusted_certs": case["trusted_certs"],
        "untrusted_intermediates": case["untrusted_intermediates"],
        "peer_certificate": case["peer_certificate"],
        "dns_name": peer["value"] if peer else "",
        "expected_emails": [peer["value"] for peer in case["expected_peer_names"]],
        "key_usages": [EXT_KEY_USAGES[usage] for usage in usages],
        "required_key_usage": sum(KEY_USAGES[usage] for usage in set(case["key_usage"])),
        "max_chain_depth": -1 if case["max_chain_depth"] is None else case["max_chain_depth"],
        "validation_seconds": epoch.days * 86400 + epoch.seconds,
        "validation_nanoseconds": epoch.microseconds * 1000,
    }


def run_native(baf, debug, cases):
    if not cases:
        return {}
    command = [str(baf), "run"]
    if not debug:
        command.append("-O")
    command.append("tools/x509_limbo")
    data = "".join(json.dumps(case) + "\n" for case in cases)
    process = subprocess.run(command, cwd=ROOT, input=data, text=True, stdout=subprocess.PIPE, check=True)
    results = [json.loads(line) for line in process.stdout.splitlines()]
    indexed = {result["id"]: result for result in results}
    if len(indexed) != len(results) or set(indexed) != {case["id"] for case in cases}:
        raise ValueError("native harness returned missing, extra or duplicate results")
    if any(result["actual_result"] not in ("SUCCESS", "FAILURE") for result in results):
        raise ValueError("native harness returned an invalid verdict")
    return indexed


def expected_outcomes(cases, baseline):
    expected = {case["id"]: case["expected_result"] for case in cases}
    if len(expected) != len(cases) or len(expected) != baseline["case_count"]:
        raise ValueError("x509-limbo baseline case count mismatch")
    for name, entry in baseline["exceptions"].items():
        if name not in expected:
            raise ValueError(f"unknown x509-limbo baseline case: {name}")
        result = entry["result"]
        if result not in ("SUCCESS", "FAILURE", "SKIPPED") or not entry["reason"].strip():
            raise ValueError(f"invalid x509-limbo baseline exception: {name}")
        if result == expected[name]:
            raise ValueError(f"redundant x509-limbo baseline exception: {name}")
        expected[name] = result
    return expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("patterns", nargs="*", default=["*"], help="testcase ID globs (default: all)")
    parser.add_argument("--baf", type=Path, default=ROOT / "build/compiler/baf")
    parser.add_argument("--vectors", type=Path, default=DEFAULT_VECTORS, help="local copy of the pinned corpus")
    parser.add_argument("--report", type=Path, default=DEFAULT_REPORT, help="JSON results file")
    parser.add_argument("--debug", action="store_true", help="run in the debug build profile")
    parser.add_argument("--at", type=datetime.fromisoformat, help="fallback time for cases without a validation time")
    parser.add_argument("--baseline", type=Path,
                        help="check full-corpus verdicts against a pinned policy baseline")
    args = parser.parse_args()
    baseline = None
    if args.baseline:
        if args.patterns != ["*"]:
            parser.error("--baseline requires a full-corpus run")
        if args.report.resolve() == args.baseline.resolve():
            parser.error("--report must be a separate file from --baseline")
        baseline = read_baseline(args.baseline, REVISION)
        fallback_time = datetime.fromisoformat(baseline["fallback_time"])
        if args.at is not None and args.at != fallback_time:
            parser.error("--at must agree with the baseline fallback time")
    else:
        fallback_time = args.at or datetime.now(timezone.utc)
    if fallback_time.tzinfo is None:
        parser.error("--at must include a timezone offset")
    cases = [case for case in load_vectors(args.vectors) if any(
        fnmatchcase(case["id"], pattern) for pattern in args.patterns
    )]
    if not cases:
        parser.error("no testcases matched")
    expected = expected_outcomes(cases, baseline) if baseline is not None else None
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.unlink(missing_ok=True)

    skipped, applicable = {}, []
    for case in cases:
        reason = skip_reason(case)
        if reason:
            skipped[case["id"]] = {"id": case["id"], "actual_result": "SKIPPED", "context": reason}
        else:
            applicable.append(native_case(case, fallback_time))

    results = run_native(args.baf.resolve(), args.debug, applicable) | skipped
    for case in cases:
        results[case["id"]]["expected_result"] = case["expected_result"]
    args.report.write_text(json.dumps({
        "version": 1,
        "harness": "baf",
        "revision": REVISION,
        "fallback_time": fallback_time.isoformat(),
        "results": [results[case["id"]] for case in cases],
    }, indent=2) + "\n")

    counts = defaultdict(Counter)
    mismatches = defaultdict(list)
    for case in cases:
        result = results[case["id"]]
        actual = result["actual_result"]
        if actual == "SKIPPED":
            status = "skipped"
        elif actual == case["expected_result"]:
            status = "matched"
        else:
            status = "unexpected success" if actual == "SUCCESS" else "unexpected failure"
            mismatches[status].append(result)
        counts[case["id"].split("::", 1)[0]][status] += 1

    print(f"x509-limbo {REVISION}; fallback time: {fallback_time.isoformat()}")
    print(f"{'Group':20} {'Matched':>8} {'Unexpected success':>18} {'Unexpected failure':>18} {'Skipped':>8}")
    total = Counter()
    for group, count in sorted(counts.items()):
        print_counts(group, count)
        total.update(count)
    print_counts("Total", total)
    for status, differences in mismatches.items():
        print(f"\n{status.capitalize()} ({len(differences)}; showing up to 20):")
        for result in differences[:20]:
            print(f"  {result['id']}: {result['context'] or 'chain accepted'}")
    print(f"\nFull results: {args.report}")
    if expected is not None:
        actual = {name: result["actual_result"] for name, result in results.items()}
        return 0 if check_outcomes(expected, actual) else 1
    return 1 if mismatches else 0


def print_counts(group, count):
    print(f"{group:20} {count['matched']:8} {count['unexpected success']:18} "
          f"{count['unexpected failure']:18} {count['skipped']:8}")


if __name__ == "__main__":
    sys.exit(main())
