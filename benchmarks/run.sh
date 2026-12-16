#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if [[ -n "${BAF_BIN:-}" ]]; then
    RESOLVED_BAF="$(realpath "$(command -v "$BAF_BIN")")"
elif [[ -x "$REPO_ROOT/build/compiler/baf" ]]; then
    RESOLVED_BAF="$REPO_ROOT/build/compiler/baf"
    export BAF_RUNTIME_LIB="${BAF_RUNTIME_LIB:-$REPO_ROOT/build/runtime/libbaf_runtime.a}"
    export BAF_STD_DIR="${BAF_STD_DIR:-$REPO_ROOT/std}"
elif command -v baf >/dev/null 2>&1; then
    RESOLVED_BAF="$(command -v baf)"
    if [[ -z "${BAF_STD_DIR:-}" && -d "$REPO_ROOT/std" ]]; then
        export BAF_STD_DIR="$REPO_ROOT/std"
    fi
else
    echo "Error: 'baf' compiler not found. Build it or set BAF_BIN." >&2
    exit 1
fi

if ! command -v go >/dev/null 2>&1; then
    echo "Error: 'go' toolchain not found in PATH." >&2
    exit 1
fi

if ! command -v cargo >/dev/null 2>&1 || ! command -v rustc >/dev/null 2>&1; then
    echo "Error: 'cargo'/'rustc' toolchain not found in PATH." >&2
    exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "Error: 'python3' not found in PATH." >&2
    exit 1
fi

exec python3 - "$SCRIPT_DIR" "$RESOLVED_BAF" "$@" <<'PYEOF'
import argparse
import difflib
import json
import os
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from collections.abc import Sequence
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
from typing import Callable

ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")


@dataclass(frozen=True)
class RuntimeBenchmark:
    cases: dict[str, tuple[str, ...]]
    scale_cpus: bool = False
    sample_unit: str = "batch"


RUNTIME_BENCHMARKS = {
    "task_runtime": RuntimeBenchmark({"spawn": ("spawn",), "mutex": ("mutex",)}, scale_cpus=True),
    "gc_alloc": RuntimeBenchmark({"": ()}, scale_cpus=True),
    "hashmap_churn": RuntimeBenchmark({"reuse": ("reuse", "8192"), "rotate": ("rotate", "8192")}),
    "json": RuntimeBenchmark({"": ("20000",)}, sample_unit="round trip"),
    "sort": RuntimeBenchmark({
        "random 1K": ("random", "1024", "512"),
        "random 32K": ("random", "32768", "128"),
        "sorted": ("sorted", "32768", "128"),
        "reverse": ("reverse", "32768", "128"),
        "nearly sorted": ("nearly_sorted", "32768", "128"),
        "few unique": ("few_unique", "32768", "128"),
        "records": ("records", "32768", "128"),
    }, sample_unit="sort"),
}
RUST_FEATURES = {
    "http_server": "http-server",
    "task_runtime": "task-runtime",
}
HTTP_BENCHMARK = "http_sustained"
HTTP_SERVER = "http_server"
HTTP_CONCURRENCIES = (16, 2048)
HTTP_DURATION = 10
LANGUAGES = {"baf": "Baf", "go": "Go", "rust": "Rust"}


def visible_len(s: str) -> int:
    return len(ANSI_RE.sub("", s))


def pad_left(s: str, width: int) -> str:
    pad = width - visible_len(s)
    return (" " * max(0, pad)) + s


def pad_right(s: str, width: int) -> str:
    pad = width - visible_len(s)
    return s + (" " * max(0, pad))


class Style:
    def __init__(self, enabled: bool) -> None:
        self.enabled = enabled

    def wrap(self, code: str, text: str) -> str:
        if not self.enabled:
            return text
        return f"\x1b[{code}m{text}\x1b[0m"

    def bold(self, text: str) -> str:
        return self.wrap("1", text)

    def dim(self, text: str) -> str:
        return self.wrap("2", text)

    def cyan(self, text: str) -> str:
        return self.wrap("36", text)

    def green(self, text: str, *, bold: bool = False) -> str:
        return self.wrap("1;32" if bold else "32", text)

    def red(self, text: str, *, bold: bool = False) -> str:
        return self.wrap("1;31" if bold else "31", text)

    def bold_cyan(self, text: str) -> str:
        return self.wrap("1;36", text)


def format_ms(ms: float) -> str:
    if ms >= 1000.0:
        return f"{ms / 1000.0:.3f} s"
    if ms >= 100.0:
        return f"{ms:.1f} ms"
    return f"{ms:.2f} ms"


def format_latency(ms: float) -> str:
    if ms < 1.0:
        return f"{ms * 1000.0:.1f} µs"
    return format_ms(ms)


def format_kb(kib: float) -> str:
    if kib >= 1024.0:
        return f"{kib / 1024.0:.2f} MB"
    return f"{kib:.0f} KB"


def format_bytes(num_bytes: float) -> str:
    if num_bytes >= 1024.0 * 1024.0:
        return f"{num_bytes / (1024.0 * 1024.0):.2f} MB"
    if num_bytes >= 1024.0:
        return f"{num_bytes / 1024.0:.1f} KB"
    return f"{num_bytes:.0f} B"


def render_table(
    title: str, headers: list[str], rows: list[list[str]], align_right: list[bool], style: Style,
    footers: list[list[str]] | None = None,
) -> None:
    widths = [visible_len(h) for h in headers]
    for row in rows + (footers if footers is not None else []):
        for i, cell in enumerate(row):
            widths[i] = max(widths[i], visible_len(cell))

    def hline(left: str, mid: str, right: str, fill: str = "─") -> str:
        segs = [fill * (w + 2) for w in widths]
        return left + mid.join(segs) + right

    def format_row(cells: list[str], is_header: bool = False) -> str:
        out = []
        for i, cell in enumerate(cells):
            if is_header:
                padded = pad_right(cell, widths[i])
                out.append(" " + style.bold(padded) + " ")
            elif align_right[i]:
                out.append(" " + pad_left(cell, widths[i]) + " ")
            else:
                out.append(" " + pad_right(cell, widths[i]) + " ")
        return "│" + "│".join(out) + "│"

    print()
    print(style.bold_cyan(title))
    print(hline("┌", "┬", "┐"))
    print(format_row(headers, is_header=True))
    print(hline("├", "┼", "┤"))
    for row in rows:
        print(format_row(row))
    if footers:
        print(hline("├", "┼", "┤"))
        for footer in footers:
            print(format_row(footer))
    print(hline("└", "┴", "┘"))


@dataclass(frozen=True)
class Comparison:
    columns: list[tuple[str, str]]
    formatter: Callable[[float], str]
    higher_is_better: bool = False


def language_columns(metric: str, label_suffix: str = "") -> list[tuple[str, str]]:
    return [(label + label_suffix, f"{lang}_{metric}") for lang, label in LANGUAGES.items()]


def render_comparison(
    title: str, results: list[dict[str, str | float]], comparisons: list[Comparison], style: Style,
    *, details: Sequence[tuple[str, str]] = (),
) -> None:
    comparisons = [
        comparison for comparison in comparisons
        if any(key in result for result in results for _, key in comparison.columns)
    ]
    headers = ["Benchmark", *(label for label, _ in details)]
    align_right = [False] * len(headers)
    for comparison in comparisons:
        headers.extend(label for label, _ in comparison.columns)
        align_right.extend([True] * len(comparison.columns))

    rows = []
    ratios = [[] for _ in comparisons]
    for result in results:
        groups = [[result.get(key) for _, key in comparison.columns] for comparison in comparisons]
        if all(value is None for group in groups for value in group):
            continue
        row = [style.bold(result["name"]), *(result[key] for _, key in details)]
        for comparison, values, group_ratios in zip(comparisons, groups, ratios):
            present = [value for value in values if value is not None]
            if not present:
                row.extend(["—"] * len(values))
                continue
            ranked = sorted(present)
            low, high = ranked[0], ranked[-1]
            bold_low = len(ranked) > 1 and low < ranked[1] and low * 2 <= ranked[1]
            bold_high = len(ranked) > 1 and high > ranked[-2] and high >= ranked[-2] * 2
            if comparison.higher_is_better:
                best, worst = high, low
                bold_best, bold_worst = bold_high, bold_low
            else:
                best, worst = low, high
                bold_best, bold_worst = bold_low, bold_high
            if len(present) == len(values) and low > 0:
                group_ratios.append([
                    best / value if comparison.higher_is_better else value / best for value in present
                ])
            for value in values:
                cell = comparison.formatter(value) if value is not None else "—"
                if best != worst:
                    if value == best:
                        cell = style.green(cell, bold=bold_best)
                    elif value == worst:
                        cell = style.red(cell, bold=bold_worst)
                row.append(cell)
        rows.append(row)
    if not rows:
        return

    footers = []
    counts = {len(group_ratios) for group_ratios in ratios}
    if any(counts):
        shared_count = len(counts) == 1
        label = f"Geomean vs. best (n={len(ratios[0])})" if shared_count else "Geomean vs. best"
        footer = [style.bold(label)] + [""] * len(details)
        for comparison, group_ratios in zip(comparisons, ratios):
            suffix = "" if shared_count else f" (n={len(group_ratios)})"
            if group_ratios:
                footer.extend(
                    style.bold(f"{statistics.geometric_mean(column):.2f}×{suffix}") for column in zip(*group_ratios)
                )
            else:
                footer.extend(["—"] * len(comparison.columns))
        footers.append(footer)
    render_table(title, headers, rows, align_right, style, footers)


def get_cpu_name() -> str:
    try:
        if sys.platform == "linux":
            with open("/proc/cpuinfo", "r", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("model name"):
                        return line.split(":", 1)[1].strip()
        elif sys.platform == "darwin":
            out = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
            if out:
                return out
    except Exception:
        pass
    return platform.processor() or platform.machine()


MEASURE_HELPER_C = r"""
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        return 2;
    }
    int binary = 1;
    const char* output = "/dev/null";
    if (strcmp(argv[1], "--output") == 0) {
        if (argc < 4) {
            return 2;
        }
        output = argv[2];
        binary = 3;
    }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        int fd = open(output, O_WRONLY);
        if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0) {
            perror("benchmark stdout");
            _exit(1);
        }
        if (fd != STDOUT_FILENO) {
            close(fd);
        }
        execv(argv[binary], argv + binary);
        _exit(127);
    }

    int status = 0;
    struct rusage ru;
    if (wait4(pid, &status, 0, &ru) < 0) {
        perror("wait4");
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }

    double elapsed_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                        (double)(t1.tv_nsec - t0.tv_nsec) / 1000000.0;
    printf("%.6f %ld\n", elapsed_ms, ru.ru_maxrss);
    return 0;
}
"""


def compile_measure_helper(tmpdir: str) -> str | None:
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        return None
    src_path = os.path.join(tmpdir, "bench_measure.c")
    bin_path = os.path.join(tmpdir, "bench_measure")
    with open(src_path, "w", encoding="utf-8") as f:
        f.write(MEASURE_HELPER_C)
    res = subprocess.run(
        [cc, "-O2", src_path, "-o", bin_path],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if res.returncode == 0 and os.path.isfile(bin_path):
        return bin_path
    return None


def run_timed_exec(binary_path: str, measure_bin: str | None = None) -> tuple[float, float]:
    if measure_bin is not None:
        res = subprocess.run(
            [measure_bin, binary_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            raise RuntimeError(
                f"{binary_path} failed (exit {res.returncode}): {res.stderr.strip()}"
            )
        parts = res.stdout.strip().split()
        elapsed_ms = float(parts[0])
        rss_kib = float(parts[1])
        if sys.platform == "darwin":
            rss_kib /= 1024.0
        return elapsed_ms, rss_kib

    t0 = time.perf_counter()
    proc = subprocess.Popen(
        [binary_path],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    _, status, rusage = os.wait4(proc.pid, 0)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    stderr_data = proc.stderr.read().decode("utf-8", errors="replace") if proc.stderr else ""
    if proc.stderr:
        proc.stderr.close()

    if os.WIFSIGNALED(status):
        raise RuntimeError(f"{binary_path} terminated by signal {os.WTERMSIG(status)}: {stderr_data}")
    if not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
        code = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -1
        raise RuntimeError(f"{binary_path} exited with code {code}: {stderr_data}")

    rss_kib = float(rusage.ru_maxrss)
    if sys.platform == "darwin":
        rss_kib /= 1024.0
    return elapsed_ms, rss_kib


def verify_outputs(name: str, baf_bin: str, go_bin: str, rust_bin: str) -> None:
    baf_res = subprocess.run([baf_bin], capture_output=True, text=True)
    if baf_res.returncode != 0:
        raise RuntimeError(f"[{name}] Baf binary failed (exit {baf_res.returncode}):\n{baf_res.stderr}")
    go_res = subprocess.run([go_bin], capture_output=True, text=True)
    if go_res.returncode != 0:
        raise RuntimeError(f"[{name}] Go binary failed (exit {go_res.returncode}):\n{go_res.stderr}")
    rust_res = subprocess.run([rust_bin], capture_output=True, text=True)
    if rust_res.returncode != 0:
        raise RuntimeError(f"[{name}] Rust binary failed (exit {rust_res.returncode}):\n{rust_res.stderr}")

    if baf_res.stdout != go_res.stdout:
        diff = "".join(
            difflib.unified_diff(
                go_res.stdout.splitlines(keepends=True),
                baf_res.stdout.splitlines(keepends=True),
                fromfile=f"{name} (go)",
                tofile=f"{name} (baf)",
            )
        )
        raise RuntimeError(f"[{name}] Output mismatch between Baf and Go:\n{diff}")

    if rust_res.stdout != baf_res.stdout:
        diff = "".join(
            difflib.unified_diff(
                baf_res.stdout.splitlines(keepends=True),
                rust_res.stdout.splitlines(keepends=True),
                fromfile=f"{name} (baf)",
                tofile=f"{name} (rust)",
            )
        )
        raise RuntimeError(f"[{name}] Output mismatch between Baf and Rust:\n{diff}")


def tail_statistic(count: int) -> str:
    return "max" if count < 1000 else "p999"


def summarize_latencies(samples: Sequence[float]) -> dict[str, float]:
    ordered = sorted(samples)
    count = len(ordered)
    median = (ordered[(count - 1) // 2] + ordered[count // 2]) / 2
    rank = (999 * count + 999) // 1000
    return {"median": median, "tail": ordered[rank - 1]}


def execution_metrics(samples: dict[str, Sequence[float]]) -> dict[str, float]:
    return {
        f"{lang}_exec_{metric}": value
        for lang, elapsed in samples.items()
        for metric, value in summarize_latencies(elapsed).items()
    }


def median_metrics(samples: dict[str, list[dict[str, float]]], metrics: dict[str, str]) -> dict[str, float]:
    medians = {}
    for lang, timings in samples.items():
        for key, metric in metrics.items():
            values = [sample[key] for sample in timings if key in sample]
            if values:
                medians[f"{lang}_{metric}"] = statistics.median(values)
    return medians


def measure_programs(name: str, binaries: dict[str, str], runs: int, measure_bin: str | None) -> dict[str, float | str]:
    verify_outputs(name, binaries["baf"], binaries["go"], binaries["rust"])
    samples = {lang: [] for lang in binaries}
    for _ in range(runs):
        for lang, binary in binaries.items():
            samples[lang].append(run_timed_exec(binary, measure_bin))
    elapsed_ms = {}
    entry: dict[str, float | str] = {}
    for lang, timings in samples.items():
        elapsed, rss = zip(*timings)
        elapsed_ms[lang] = elapsed
        entry[f"{lang}_rss"] = statistics.median(rss)
    entry.update(execution_metrics(elapsed_ms))
    return entry


def wait_with_rusage(process: subprocess.Popen[bytes], timeout_s: float) -> tuple[int, float]:
    deadline = time.monotonic() + timeout_s
    delay = 0.001
    while True:
        pid, status, rusage = os.wait4(process.pid, os.WNOHANG)
        if pid != 0:
            if os.WIFSIGNALED(status):
                process.returncode = -os.WTERMSIG(status)
            elif os.WIFEXITED(status):
                process.returncode = os.WEXITSTATUS(status)
            else:
                process.returncode = 1
            rss_kib = float(rusage.ru_maxrss)
            if sys.platform == "darwin":
                rss_kib /= 1024.0
            return status, rss_kib
        if time.monotonic() >= deadline:
            os.killpg(process.pid, signal.SIGKILL)
            os.wait4(process.pid, 0)
            process.returncode = -signal.SIGKILL
            raise RuntimeError(f"timed out after {int(timeout_s)} seconds")
        time.sleep(min(delay, max(0.0, deadline - time.monotonic())))
        delay = min(delay * 1.5, 0.02)


def run_runtime_program(
    binary: str, args: list[str], measure_bin: str | None,
) -> tuple[tuple[int, int, int], dict[str, float]]:
    with tempfile.NamedTemporaryFile() as output, tempfile.TemporaryFile() as stderr_file:
        if measure_bin:
            command = [measure_bin, "--output", output.name, binary, *args]
            with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=stderr_file, start_new_session=True) as process:
                try:
                    measurement, _ = process.communicate(timeout=60)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.communicate()
                    raise RuntimeError("timed out after 60 seconds") from None
                if process.returncode:
                    stderr_file.seek(0)
                    message = stderr_file.read().decode(errors="replace").strip()
                    raise RuntimeError(f"exited with status {process.returncode}: {message}")
            rss_kib = float(measurement.split()[1])
            if sys.platform == "darwin":
                rss_kib /= 1024.0
        else:
            command = [binary, *args]
            process = subprocess.Popen(command, stdout=output, stderr=stderr_file, start_new_session=True)
            try:
                status, rss_kib = wait_with_rusage(process, 60.0)
            except BaseException:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
                raise
            if os.WIFSIGNALED(status) or not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
                stderr_file.seek(0)
                message = stderr_file.read().decode(errors="replace").strip()
                raise RuntimeError(f"exited with status {process.returncode}: {message}")

        output.seek(0)
        try:
            checksum, work, elapsed_ns = map(int, output.readline().split())
            samples_ns = list(map(int, output))
            if work < 1 or elapsed_ns < 1 or not samples_ns:
                raise ValueError("missing or invalid measurement")
            if min(samples_ns) < 1:
                raise ValueError("nonpositive latency sample")
        except ValueError as err:
            raise RuntimeError(f"invalid benchmark output: {err}") from err

    values = {
        "rss": rss_kib,
        **{f"latency_{metric}": value / 1e6 for metric, value in summarize_latencies(samples_ns).items()},
    }
    return (checksum, work, len(samples_ns)), values


def measure_runtime_cases(
    name: str, binaries: dict[str, str], runs: int, measure_bin: str | None,
) -> list[dict[str, float | str]]:
    benchmark = RUNTIME_BENCHMARKS[name]
    has_affinity = hasattr(os, "sched_getaffinity") and hasattr(os, "sched_setaffinity")
    original_affinity = os.sched_getaffinity(0) if has_affinity else None
    available = sorted(original_affinity) if original_affinity is not None else list(range(os.cpu_count() or 1))
    cpu_counts = sorted({1, min(4, len(available))}) if benchmark.scale_cpus else [1]
    entries: list[dict[str, float | str]] = []
    languages = list(binaries)
    try:
        for case, case_args in benchmark.cases.items():
            expected = None
            for cpus in cpu_counts:
                if has_affinity:
                    os.sched_setaffinity(0, available[:cpus])
                arguments = list(case_args)
                if benchmark.scale_cpus:
                    arguments.append(str(cpus))
                cpu_label = f"{cpus} CPU" if cpus == 1 else f"{cpus} CPUs"
                case_desc = ", ".join(part for part in (case, cpu_label) if part)
                samples: dict[str, list[dict[str, float]]] = {lang: [] for lang in binaries}
                for run in range(runs):
                    offset = run % len(languages)
                    for lang in languages[offset:] + languages[:offset]:
                        try:
                            verified, sample = run_runtime_program(binaries[lang], arguments, measure_bin)
                        except RuntimeError as err:
                            raise RuntimeError(f"{case_desc}, {lang}: {err}") from err
                        if expected is None:
                            expected = verified
                        if verified != expected:
                            raise RuntimeError(
                                f"{case_desc}, {lang}: checksum, work, and sample count "
                                f"were {verified}, expected {expected}"
                            )
                        samples[lang].append(sample)
                entries.append({
                    "name": f"{name} ({case_desc})",
                    "sample_unit": benchmark.sample_unit,
                    **median_metrics(samples, {
                        key: key for key in ("rss", "latency_median", "latency_tail")
                    }),
                })
    finally:
        if has_affinity and original_affinity is not None:
            os.sched_setaffinity(0, original_affinity)
    return entries


def read_proc_hwm_kib(pid: int) -> float | None:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmHWM:"):
                    return float(line.split()[1])
    except OSError:
        pass
    return None


@contextmanager
def temporary_affinity(cpus: tuple[int, ...]):
    if not cpus:
        yield
        return
    original = os.sched_getaffinity(0)
    os.sched_setaffinity(0, cpus)
    try:
        yield
    finally:
        os.sched_setaffinity(0, original)


def http_cpu_sets() -> tuple[tuple[int, ...], tuple[int, ...]]:
    if not hasattr(os, "sched_getaffinity") or not hasattr(os, "sched_setaffinity"):
        return (), ()
    available = sorted(os.sched_getaffinity(0))
    count = min(4, len(available) // 2)
    return tuple(available[:count]), tuple(available[count:2 * count])


def measure_http(
    binary: str, load_bin: str, load_args: list[str], *,
    server_cpus: tuple[int, ...], client_cpus: tuple[int, ...], timeout: float,
) -> dict[str, float]:
    reaped = False
    with tempfile.TemporaryFile() as log, ExitStack() as cleanup:
        with temporary_affinity(server_cpus):
            server = cleanup.enter_context(subprocess.Popen([binary], stdout=log, stderr=subprocess.STDOUT))
        try:
            deadline = time.monotonic() + 10
            while True:
                line, newline, _ = os.pread(log.fileno(), 256, 0).partition(b"\n")
                if newline and re.fullmatch(rb"127\.0\.0\.1:[1-9][0-9]{0,4}", line):
                    break
                if newline or server.poll() is not None:
                    raise RuntimeError("server failed to announce its listen address")
                if time.monotonic() >= deadline:
                    raise RuntimeError("server startup timed out")
                time.sleep(0.01)

            command = [load_bin, *load_args, line.decode("ascii")]
            try:
                with temporary_affinity(client_cpus):
                    load = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
            except subprocess.TimeoutExpired as err:
                raise RuntimeError(f"HTTP client timed out after {timeout:g} seconds") from err
            if server.poll() is not None:
                raise RuntimeError(f"server exited during the run (exit {server.returncode})")
            if load.returncode != 0:
                raise RuntimeError(f"HTTP client failed (exit {load.returncode}): {load.stderr.strip()}")
            try:
                result = json.loads(load.stdout)
            except json.JSONDecodeError as err:
                raise RuntimeError(f"invalid HTTP client output: {err}") from err
            rss_kib = read_proc_hwm_kib(server.pid)
            if rss_kib is None:
                server.terminate()
                try:
                    _, status, rusage = os.wait4(server.pid, 0)
                    reaped = True
                    server.returncode = -os.WTERMSIG(status) if os.WIFSIGNALED(status) else os.WEXITSTATUS(status)
                    rss_kib = float(rusage.ru_maxrss)
                    if sys.platform == "darwin":
                        rss_kib /= 1024.0
                except ChildProcessError:
                    rss_kib = 0.0
            result["rss_kib"] = rss_kib
            return result
        except RuntimeError as err:
            server_log = os.pread(log.fileno(), 4096, 0).decode(errors="replace").strip()
            raise RuntimeError(f"{err}\nServer output:\n{server_log}") from err
        finally:
            if not reaped and server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


def measure_http_sustained(
    binaries: dict[str, str], load_bin: str,
) -> list[dict[str, float | str]]:
    entries = []
    server_cpus, client_cpus = http_cpu_sets()
    for concurrency in HTTP_CONCURRENCIES:
        load_args = ["-duration", f"{HTTP_DURATION}s", "-concurrency", str(concurrency)]
        entry: dict[str, float | str] = {"name": f"{HTTP_BENCHMARK} ({concurrency:,} clients)"}
        for lang, binary in binaries.items():
            try:
                sample = measure_http(
                    binary, load_bin, load_args, server_cpus=server_cpus, client_cpus=client_cpus,
                    timeout=HTTP_DURATION + 25,
                )
                entry.update({
                    f"{lang}_rps": sample["requests_per_second"],
                    f"{lang}_http_median": sample["median_ms"],
                    f"{lang}_http_p999": sample["p999_ms"],
                    f"{lang}_rss": sample["rss_kib"],
                })
            except (KeyError, RuntimeError) as err:
                raise RuntimeError(
                    f"{LANGUAGES[lang]} sustained HTTP benchmark with {concurrency:,} clients failed: {err}"
                ) from err
        entries.append(entry)
    return entries


def discover_benchmarks(bench_root: str) -> list[str]:
    preferred = [
        "matmul", "hashmap", "hashmap_churn", "binary_trees", "task_runtime",
        "gc_alloc", "json", "sort", HTTP_BENCHMARK,
    ]
    found = []
    for entry in sorted(os.listdir(bench_root)):
        full = os.path.join(bench_root, entry)
        if (
            os.path.isdir(full)
            and os.path.isfile(os.path.join(full, "main.baf"))
            and os.path.isfile(os.path.join(full, "main.go"))
            and os.path.isfile(os.path.join(full, "main.rs"))
        ):
            found.append(HTTP_BENCHMARK if entry == HTTP_SERVER else entry)
    ordered = [b for b in preferred if b in found]
    for b in found:
        if b not in ordered:
            ordered.append(b)
    return ordered


def main() -> int:
    bench_root = sys.argv[1]
    baf_compiler = sys.argv[2]
    cli_args = sys.argv[3:]

    parser = argparse.ArgumentParser(
        prog="benchmarks/run.sh",
        description="Benchmark Baf, Go, and Rust programs and HTTP servers.",
    )
    parser.add_argument(
        "-n", "--runs",
        type=int,
        default=5,
        help="Timed execution runs per program benchmark (default: 5, reports median).",
    )
    parser.add_argument(
        "--compile-runs",
        type=int,
        default=3,
        help="Timed compile runs per benchmark (default: 3, reports median).",
    )
    parser.add_argument(
        "--only",
        action="append",
        default=[],
        help="Run only specified benchmark(s) (repeatable or comma-separated).",
    )
    parser.add_argument(
        "--no-color",
        action="store_true",
        help="Disable ANSI color output.",
    )
    args = parser.parse_args(cli_args)

    if args.runs < 1 or args.compile_runs < 1:
        print("Error: --runs and --compile-runs must be >= 1.", file=sys.stderr)
        return 1

    use_color = (not args.no_color) and sys.stdout.isatty() and ("NO_COLOR" not in os.environ)
    style = Style(use_color)

    all_benchmarks = discover_benchmarks(bench_root)
    if args.only:
        requested: list[str] = []
        for item in args.only:
            for part in item.split(","):
                p = part.strip()
                if p:
                    requested.append(p)
        unknown = [r for r in requested if r not in all_benchmarks]
        if unknown:
            print(
                f"Error: unknown benchmark(s): {', '.join(unknown)}. Available: {', '.join(all_benchmarks)}",
                file=sys.stderr,
            )
            return 1
        benchmarks = [b for b in all_benchmarks if b in requested]
    else:
        benchmarks = all_benchmarks

    if not benchmarks:
        print("Error: no benchmarks found.", file=sys.stderr)
        return 1
    http_selected = HTTP_BENCHMARK in benchmarks
    builds = [HTTP_SERVER if name == HTTP_BENCHMARK else name for name in benchmarks]

    baf_version = subprocess.check_output([baf_compiler, "version"], text=True).strip()
    go_version = subprocess.check_output(["go", "version"], text=True).strip()
    rust_version = subprocess.check_output(["rustc", "--version"], text=True).strip()
    cpu_name = get_cpu_name()
    os_info = f"{platform.system()} {platform.machine()}"

    print(style.bold("Baf vs Go vs Rust Benchmarks"))
    print(style.dim(f"  Baf:     {baf_version} (execution: --optimized)"))
    print(style.dim(f"  Go:      {go_version}"))
    print(style.dim(f"  Rust:    {rust_version} (execution: --release, -C target-cpu=native)"))
    print(style.dim(f"  Host:    {cpu_name} ({os_info})"))
    print(style.dim(f"  Config:  {args.runs} program exec runs (median), {args.compile_runs} compile runs (median)"))
    if http_selected:
        clients = " and ".join(f"{count:,}" for count in HTTP_CONCURRENCIES)
        print(style.dim(f"  Sustained HTTP: {clients} clients, {HTTP_DURATION}s each, one run per language"))
    print()

    results = []
    with tempfile.TemporaryDirectory(prefix="baf_bench_") as tmpdir:
        measure_bin = None if builds == [HTTP_SERVER] else compile_measure_helper(tmpdir)

        # Pre-warm a baseline Go build cache so stdlib compilation is cached once.
        gocache_base = os.path.join(tmpdir, "gocache_base")
        os.makedirs(gocache_base, exist_ok=True)
        warmup_go = os.path.join(tmpdir, "warmup.go")
        warmup_bin = os.path.join(tmpdir, "warmup_bin")
        with open(warmup_go, "w", encoding="utf-8") as f:
            f.write('package main\nimport (json "encoding/json/v2"; "fmt"; "strconv")\nfunc main() { out, _ := json.Marshal(1); fmt.Println(strconv.Itoa(1), len(out)) }\n')
        warmup_env = os.environ.copy()
        warmup_env["GOCACHE"] = gocache_base
        subprocess.run(
            ["go", "build", "-buildvcs=false", "-o", warmup_bin, warmup_go],
            cwd=bench_root,
            env=warmup_env,
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )

        http_load = os.path.join(tmpdir, "http_load")
        if http_selected:
            # Building the load client also warms net/http for the Go server.
            res = subprocess.run(
                ["go", "build", "-buildvcs=false", "-o", http_load, "./http_server/load"],
                cwd=bench_root,
                env=warmup_env,
                capture_output=True,
                text=True,
            )
            if res.returncode != 0:
                print(style.red("HTTP client build failed."), file=sys.stderr)
                print(res.stderr, file=sys.stderr)
                return 1

        # Cache Cargo dependencies for both profiles before timing the benchmark crates.
        cargo_options = ["--manifest-path", os.path.join(bench_root, "Cargo.toml"), "--color", "never"]
        if os.path.isfile(os.path.join(bench_root, "Cargo.lock")):
            cargo_options.append("--locked")
        rust_target = os.path.join(tmpdir, "rust_target")
        rust_dev_env = os.environ.copy()
        rust_dev_env["CARGO_TARGET_DIR"] = rust_target
        rust_release_env = rust_dev_env.copy()
        rustflags = rust_release_env.get("CARGO_ENCODED_RUSTFLAGS")
        if rustflags is None:
            rustflags = "\x1f".join(rust_release_env.get("RUSTFLAGS", "").split())
        rust_release_env["CARGO_ENCODED_RUSTFLAGS"] = "\x1f".join(
            flag for flag in (rustflags, "-Ctarget-cpu=native") if flag
        )
        rust_profiles = {"release": rust_release_env, "dev": rust_dev_env}
        selected_features = sorted({RUST_FEATURES.get(name, "") for name in builds})
        for profile, rust_env in rust_profiles.items():
            for feature in selected_features:
                features = ["--features", feature] if feature else []
                res = subprocess.run(
                    ["cargo", "build", *cargo_options, "--profile", profile, *features, "--bin", "matmul"],
                    cwd=bench_root,
                    env=rust_env,
                    capture_output=True,
                    text=True,
                )
                if res.returncode != 0:
                    print(style.red(f"Cargo {profile} cache warmup failed."), file=sys.stderr)
                    print(res.stderr, file=sys.stderr)
                    return 1

        for idx, (label, name) in enumerate(zip(benchmarks, builds)):
            print(f"▸ [{idx + 1}/{len(builds)}] {style.bold(label)} ... ", end="", flush=True)
            baf_src = os.path.join(bench_root, name, "main.baf")
            go_src = f"./{name}/main.go"
            baf_out = os.path.join(tmpdir, f"{name}_baf")
            go_out = os.path.join(tmpdir, f"{name}_go")
            rust_out = os.path.join(rust_target, "release", name)

            baf_build_times: dict[str, float] = {}
            for profile, flags, output in (
                ("optimized", ["--optimized"], baf_out),
                ("unoptimized", ["--debug"], os.path.join(tmpdir, f"{name}_baf_unoptimized")),
            ):
                times = []
                for _ in range(args.compile_runs):
                    if os.path.exists(output):
                        os.remove(output)
                    t0 = time.perf_counter()
                    res = subprocess.run(
                        [baf_compiler, "build", *flags, baf_src, "-o", output],
                        cwd=bench_root,
                        capture_output=True,
                        text=True,
                    )
                    elapsed_ms = (time.perf_counter() - t0) * 1000.0
                    if res.returncode != 0:
                        print(style.red("FAIL"))
                        print(f"Baf {profile} build failed for {name}:\n{res.stderr}", file=sys.stderr)
                        return 1
                    times.append(elapsed_ms)
                baf_build_times[profile] = statistics.median(times)

            # Compile Go (using a fresh copy of the warmed stdlib cache per run)
            go_compile_times: list[float] = []
            for run_i in range(args.compile_runs):
                if os.path.exists(go_out):
                    os.remove(go_out)
                run_cache = os.path.join(tmpdir, f"gocache_{name}_{run_i}")
                shutil.copytree(gocache_base, run_cache)
                env = os.environ.copy()
                env["GOCACHE"] = run_cache
                t0 = time.perf_counter()
                res = subprocess.run(
                    ["go", "build", "-buildvcs=false", "-o", go_out, go_src],
                    cwd=bench_root,
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                )
                elapsed_ms = (time.perf_counter() - t0) * 1000.0
                shutil.rmtree(run_cache, ignore_errors=True)
                if res.returncode != 0:
                    print(style.red("FAIL"))
                    print(res.stderr, file=sys.stderr)
                    return 1
                go_compile_times.append(elapsed_ms)

            # Clean only the selected profile's benchmark artifacts so dependencies stay cached.
            rust_build_times: dict[str, float] = {}
            feature = RUST_FEATURES.get(name)
            features = ["--features", feature] if feature else []
            for profile, rust_env in rust_profiles.items():
                profile_options = [*cargo_options, "--profile", profile, "--offline"]
                times = []
                for _ in range(args.compile_runs):
                    subprocess.run(
                        ["cargo", "clean", *profile_options, "-p", "baf-benchmarks"],
                        cwd=bench_root,
                        env=rust_env,
                        check=True,
                        stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL,
                    )
                    t0 = time.perf_counter()
                    res = subprocess.run(
                        ["cargo", "build", *profile_options, *features, "--bin", name],
                        cwd=bench_root,
                        env=rust_env,
                        capture_output=True,
                        text=True,
                    )
                    elapsed_ms = (time.perf_counter() - t0) * 1000.0
                    if res.returncode != 0:
                        print(style.red("FAIL"))
                        print(f"Cargo {profile} build failed for {name}:\n{res.stderr}", file=sys.stderr)
                        return 1
                    if "Compiling baf-benchmarks" not in res.stderr:
                        print(style.red("FAIL"))
                        print(f"Expected Cargo to recompile {name} ({profile}), got:\n{res.stderr}", file=sys.stderr)
                        return 1
                    times.append(elapsed_ms)
                rust_build_times[profile] = statistics.median(times)

            baf_size = os.path.getsize(baf_out)
            go_size = os.path.getsize(go_out)
            rust_size = os.path.getsize(rust_out)

            binaries = {"baf": baf_out, "go": go_out, "rust": rust_out}
            execution = {}
            runtime_entries: list[dict[str, float | str]] = []
            if name == HTTP_SERVER:
                try:
                    runtime_entries = measure_http_sustained(binaries, http_load)
                except RuntimeError as err:
                    print(style.red("FAIL"))
                    print(err, file=sys.stderr)
                    return 1
                print(style.green("ok") + style.dim(" (HTTP responses verified)"))
            elif name in RUNTIME_BENCHMARKS:
                try:
                    runtime_entries = measure_runtime_cases(name, binaries, args.runs, measure_bin)
                except RuntimeError as err:
                    print(style.red("FAIL"))
                    print(f"{name}: {err}", file=sys.stderr)
                    return 1
                print(style.green("ok") + style.dim(" (checksums verified)"))
            else:
                execution = measure_programs(name, binaries, args.runs, measure_bin)
                print(style.green("ok") + style.dim(" (output verified)"))

            results.append({
                "name": label,
                **execution,
                "baf_build": baf_build_times["optimized"],
                "baf_build_unoptimized": baf_build_times["unoptimized"],
                "go_build": statistics.median(go_compile_times),
                "rust_build": rust_build_times["release"],
                "rust_build_dev": rust_build_times["dev"],
                "baf_size": float(baf_size),
                "go_size": float(go_size),
                "rust_size": float(rust_size),
            })
            results.extend(runtime_entries)

    for title, prefix, details in (
        ("Execution Time per Run", "exec", ()),
        ("Sample Latency (median across runs)", "latency", [("Sample", "sample_unit")]),
    ):
        comparisons = [
            Comparison(language_columns(f"{prefix}_{metric}", f" {metric}"), format_latency)
            for metric in ("median", "tail")
        ]
        render_comparison(title, results, comparisons, style, details=details)
    tables = [
        ("HTTP Requests/s", [
            Comparison(language_columns("rps"), lambda value: f"{value:,.0f}", higher_is_better=True),
        ]),
        ("HTTP Request Latency", [
            Comparison(language_columns("http_median", " median"), format_latency),
            Comparison(language_columns("http_p999", " p99.9"), format_latency),
        ]),
        ("Peak Memory RSS", [Comparison(language_columns("rss"), format_kb)]),
        ("Compile Time (median)", [Comparison([
            ("Baf (optimized)", "baf_build"),
            ("Baf (unoptimized)", "baf_build_unoptimized"),
            ("Go", "go_build"),
            ("Rust (release)", "rust_build"),
            ("Rust (dev)", "rust_build_dev"),
        ], format_ms)]),
        ("Binary Size", [Comparison(language_columns("size"), format_bytes)]),
    ]
    for title, comparisons in tables:
        render_comparison(title, results, comparisons, style)

    print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
PYEOF
