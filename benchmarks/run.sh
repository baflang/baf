#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if [[ -n "${BAF_BIN:-}" ]]; then
    RESOLVED_BAF="$(realpath "$(command -v "$BAF_BIN")")"
elif [[ -x "$REPO_ROOT/build/compiler/baf" ]]; then
    RESOLVED_BAF="$REPO_ROOT/build/compiler/baf"
    export BAF_RUNTIME_LIB="${BAF_RUNTIME_LIB:-$REPO_ROOT/build/runtime/libbaf_runtime.a}"
elif command -v baf >/dev/null 2>&1; then
    RESOLVED_BAF="$(command -v baf)"
else
    echo "Error: 'baf' compiler not found. Build it or set BAF_BIN." >&2
    exit 1
fi

export BAF_STD_DIR="$(realpath "${BAF_STD_DIR:-$REPO_ROOT/std}")"

if ! command -v python3 >/dev/null 2>&1; then
    echo "Error: 'python3' not found in PATH." >&2
    exit 1
fi

exec python3 - "$SCRIPT_DIR" "$RESOLVED_BAF" "$@" <<'PYEOF'
import argparse
import difflib
import hashlib
import json
import os
import platform
import re
import select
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
from pathlib import Path
from typing import Callable

ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")


@dataclass(frozen=True)
class RuntimeBenchmark:
    cases: dict[str, tuple[str, ...]]
    scale_cpus: bool = False
    sample_unit: str = "batch"


RUNTIME_BENCHMARKS = {
    "task_runtime": RuntimeBenchmark(
        {"spawn": ("spawn",), "idle": ("idle",), "mutex": ("mutex",)}, scale_cpus=True,
    ),
    "gc_alloc": RuntimeBenchmark({"": ()}, scale_cpus=True),
    "hashmap_churn": RuntimeBenchmark({"reuse": ("reuse", "8192"), "rotate": ("rotate", "8192")}),
    "json": RuntimeBenchmark({"": ("20000",)}, sample_unit="round trip"),
    "regexp": RuntimeBenchmark({"logs": ("logs", "2048"), "scan": ("scan", "256")}, sample_unit="batch"),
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
    "json": "json",
    "regexp": "regexp",
    "task_runtime": "task-runtime",
}
GC_PAUSE = "gc_pause"
GC_PAUSE_HEAPS_MIB = (16, 256)
GC_PAUSE_COLLECTIONS = 5
HTTP_BENCHMARK = "http_sustained"
HTTP_SERVER = "http_server"
HTTP_CONCURRENCIES = (16, 2048, 10000)
HTTP_DURATION = 10
HTTP_IDLE = "http_idle"
HTTP_IDLE_CONNECTIONS = (10_000, 100_000)
HTTP_IDLE_RATE = 10_000
HTTP_IDLE_DURATION = 30
# Selected only with --only: each takes minutes and needs Go.
OPT_IN_BENCHMARKS = (GC_PAUSE, HTTP_IDLE)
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


def format_comparison_values(
    values: Sequence[float | None], formatter: Callable[[float], str], style: Style,
    *, higher_is_better: bool = False,
) -> list[str]:
    cells = [formatter(value) if value is not None else "—" for value in values]
    ranked = sorted(value for value in values if value is not None)
    if len(ranked) < 2 or ranked[0] == ranked[-1]:
        return cells

    low, high = ranked[0], ranked[-1]
    bold_low = low < ranked[1] and low * 2 <= ranked[1]
    bold_high = high > ranked[-2] and high >= ranked[-2] * 2
    color_low, color_high = (style.red, style.green) if higher_is_better else (style.green, style.red)
    for i, value in enumerate(values):
        if value == low:
            cells[i] = color_low(cells[i], bold=bold_low)
        elif value == high:
            cells[i] = color_high(cells[i], bold=bold_high)
    return cells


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
            if len(present) == len(values) and len(present) > 1 and min(present) > 0:
                if comparison.higher_is_better:
                    best = max(present)
                    group_ratios.append([best / value for value in present])
                else:
                    best = min(present)
                    group_ratios.append([value / best for value in present])
            row.extend(format_comparison_values(
                values, comparison.formatter, style, higher_is_better=comparison.higher_is_better,
            ))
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


def run_sampled_program(
    binary: str, args: list[str], measure_bin: str | None, *, env: dict[str, str] | None = None,
) -> tuple[bytes, float]:
    with tempfile.NamedTemporaryFile() as output, tempfile.TemporaryFile() as stderr_file:
        if measure_bin:
            command = [measure_bin, "--output", output.name, binary, *args]
            with subprocess.Popen(
                command, stdout=subprocess.PIPE, stderr=stderr_file, start_new_session=True, env=env,
            ) as process:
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
            process = subprocess.Popen(command, stdout=output, stderr=stderr_file, start_new_session=True, env=env)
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
        return output.read(), rss_kib


def run_runtime_program(
    binary: str, args: list[str], measure_bin: str | None,
) -> tuple[tuple[int, int, int], dict[str, float]]:
    output, rss_kib = run_sampled_program(binary, args, measure_bin)
    header, _, samples = output.partition(b"\n")
    try:
        checksum, work, elapsed_ns = map(int, header.split())
        samples_ns = list(map(int, samples.splitlines()))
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


def read_proc_status_kib(pid: int, field: str) -> float | None:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith(field + ":"):
                    return float(line.split()[1])
    except OSError:
        pass
    return None


def read_proc_hwm_kib(pid: int) -> float | None:
    return read_proc_status_kib(pid, "VmHWM")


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


def read_gc_pause_result(output: bytes, shape: str, heap_mib: int) -> tuple[int, int, int, int]:
    header, *collections, summary, timer = output.splitlines()
    heap = dict(field.split(b"=", 1) for field in header.split())
    stats = dict(field.split(b"=", 1) for field in summary.split())
    timer_stats = dict(field.split(b"=", 1) for field in timer.split())
    live_bytes = int(heap[b"live_bytes"])
    median_ns = int(stats[b"median_pause_ns"])
    max_ns = int(stats[b"max_pause_ns"])
    timer_ns = int(timer_stats[b"max_timer_late_ns"])
    if (heap[b"shape"] != shape.encode("ascii") or int(heap[b"target_mib"]) != heap_mib
        or len(collections) != GC_PAUSE_COLLECTIONS or int(stats[b"collections"]) != GC_PAUSE_COLLECTIONS
        or live_bytes <= 0 or not 0 < median_ns <= max_ns
        or int(timer_stats[b"timer_wakes"]) <= 0 or timer_ns < 0):
        raise ValueError("unexpected heap or incomplete pause measurement")
    return live_bytes, median_ns, max_ns, timer_ns


@dataclass(frozen=True)
class GCPauseReport:
    heap_mib: int
    cpu_count: str
    measurements: dict[str, dict[str, dict[str, float]]]


def measure_gc_pauses(
    binaries: dict[str, str], heaps_mib: Sequence[int], runs: int, measure_bin: str | None,
) -> list[GCPauseReport]:
    has_affinity = hasattr(os, "sched_getaffinity") and hasattr(os, "sched_setaffinity")
    cpus = tuple(sorted(os.sched_getaffinity(0))[:4]) if has_affinity else ()
    cpu_count = str(len(cpus)) if cpus else "—"
    go_env = dict(os.environ, GOMAXPROCS=cpu_count) if cpus else None
    languages = list(binaries)
    reports = []
    with temporary_affinity(cpus):
        for heap_mib in heaps_mib:
            measurements = {}
            for shape in ("graph", "bytes"):
                samples = {lang: [] for lang in languages}
                arguments = [shape, str(heap_mib), str(GC_PAUSE_COLLECTIONS)]
                for run in range(runs):
                    offset = run % len(languages)
                    for lang in languages[offset:] + languages[:offset]:
                        try:
                            output, rss_kib = run_sampled_program(
                                binaries[lang], arguments, measure_bin, env=go_env if lang == "go" else None,
                            )
                            sample = read_gc_pause_result(output, shape, heap_mib)
                        except (KeyError, ValueError, RuntimeError) as err:
                            raise RuntimeError(f"{LANGUAGES[lang]}, {shape}, {heap_mib} MiB: {err}") from err
                        samples[lang].append((*sample, rss_kib))

                measurements[shape] = {}
                for lang, runs_for_lang in samples.items():
                    live, medians, maxima, delays, rss = zip(*runs_for_lang)
                    measurements[shape][lang] = {
                        "live_heap": statistics.median(live) / 2**20,
                        "median_pause": statistics.median(medians) / 1e6,
                        "max_pause": max(maxima) / 1e6,
                        "max_timer_delay": max(delays) / 1e6,
                        "rss": statistics.median(rss),
                    }
            reports.append(GCPauseReport(heap_mib, cpu_count, measurements))
    return reports


def render_gc_pauses(reports: list[GCPauseReport], style: Style) -> None:
    for report in reports:
        headers = ["Metric"]
        live_heaps = []
        for shape, runtimes in report.measurements.items():
            headers.extend(f"{shape.capitalize()} {LANGUAGES[lang]}" for lang in runtimes)
            live_heaps.extend(f"{metrics['live_heap']:.1f} MiB" for metrics in runtimes.values())

        rows = [
            [style.bold("CPUs"), *([report.cpu_count] * (len(headers) - 1))],
            [style.bold("Live heap"), *live_heaps],
        ]
        for label, metric, formatter in (
            ("Median pause", "median_pause", format_latency),
            ("Max pause", "max_pause", format_latency),
            ("Max timer delay", "max_timer_delay", format_latency),
            ("Peak RSS", "rss", format_kb),
        ):
            row = [style.bold(label)]
            for runtimes in report.measurements.values():
                values = [metrics[metric] for metrics in runtimes.values()]
                row.extend(format_comparison_values(values, formatter, style))
            rows.append(row)
        render_table(
            f"GC Pauses per Cycle ({report.heap_mib} MiB target)",
            headers, rows, [False] + [True] * (len(headers) - 1), style,
        )


def http_cpu_sets() -> tuple[tuple[int, ...], tuple[int, ...]]:
    if not hasattr(os, "sched_getaffinity") or not hasattr(os, "sched_setaffinity"):
        return (), ()
    available = sorted(os.sched_getaffinity(0))
    count = min(4, len(available) // 2)
    return tuple(available[:count]), tuple(available[count:2 * count])


def run_load_with_phases(
    command: list[str], server: subprocess.Popen, timeout: float,
) -> tuple[subprocess.CompletedProcess, dict[str, float]]:
    """Run the load generator with -handshake, reading the server's RSS at each phase it announces."""
    deadline = time.monotonic() + timeout
    rss: dict[str, float] = {}
    output = bytearray()
    pending = b""
    with tempfile.TemporaryFile() as err_log:
        load = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err_log)
        try:
            fd = load.stdout.fileno()
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise subprocess.TimeoutExpired(command, timeout)
                ready, _, _ = select.select([fd], [], [], remaining)
                if not ready:
                    continue
                chunk = os.read(fd, 4096)
                if not chunk:
                    break
                pending += chunk
                while b"\n" in pending:
                    line, _, pending = pending.partition(b"\n")
                    if line in (b"connected", b"measured"):
                        if server.poll() is not None:
                            raise RuntimeError(f"server exited during the run (exit {server.returncode})")
                        value = read_proc_status_kib(server.pid, "VmRSS")
                        if value is not None:
                            rss[line.decode()] = value
                        load.stdin.write(b"\n")
                        load.stdin.flush()
                    else:
                        output += line + b"\n"
            output += pending
            load.wait(timeout=max(0.1, deadline - time.monotonic()))
        finally:
            if load.poll() is None:
                load.kill()
                load.wait()
        err_log.seek(0)
        stderr = err_log.read().decode(errors="replace")
    return subprocess.CompletedProcess(command, load.returncode, output.decode(errors="replace"), stderr), rss


def measure_http(
    binary: str, load_bin: str, load_args: list[str], *,
    server_cpus: tuple[int, ...], client_cpus: tuple[int, ...], timeout: float, phases: bool = False,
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
            phase_rss: dict[str, float] = {}
            baseline_rss = read_proc_status_kib(server.pid, "VmRSS")
            try:
                with temporary_affinity(client_cpus):
                    if phases:
                        load, phase_rss = run_load_with_phases([*command[:-1], "-handshake", command[-1]],
                                                               server, timeout)
                    else:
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
            if phases:
                if baseline_rss is None or set(phase_rss) != {"connected", "measured"}:
                    raise RuntimeError("could not read the server's RSS at each load phase")
                result["rss_baseline_kib"] = baseline_rss
                result.update({f"rss_{name}_kib": value for name, value in phase_rss.items()})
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


def ensure_open_files(count: int) -> None:
    import resource
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < count:
        if hard != resource.RLIM_INFINITY and hard < count:
            raise RuntimeError(f"the open-file limit is {hard:,}; {HTTP_IDLE} needs {count:,} (raise it with ulimit -Hn)")
        resource.setrlimit(resource.RLIMIT_NOFILE, (count, hard))


def read_int_file(path: str) -> int | None:
    try:
        with open(path, "r", encoding="ascii") as f:
            return int(f.read().strip())
    except (OSError, ValueError):
        return None


def wait_for_conntrack_room(conns: int) -> None:
    # Netfilter tracks loopback connections when a firewall is active, and it
    # drops new SYNs once the table is full. Entries of closed connections
    # linger, so let the previous case's entries expire first.
    limit = read_int_file("/proc/sys/net/netfilter/nf_conntrack_max")
    if limit is None:
        return
    needed = conns * 11 // 10 + 1000
    if limit < needed:
        raise RuntimeError(
            f"the connection tracking table holds {limit:,} entries; {conns:,} connections need about {needed:,} "
            f"(raise net.netfilter.nf_conntrack_max)"
        )
    deadline = time.monotonic() + 180
    while True:
        count = read_int_file("/proc/sys/net/netfilter/nf_conntrack_count")
        if count is None or count + needed <= limit:
            return
        if time.monotonic() >= deadline:
            raise RuntimeError(f"the connection tracking table stayed at {count:,} of {limit:,} entries")
        time.sleep(1)


def measure_http_idle(
    binaries: dict[str, str], load_bin: str,
) -> list[dict[str, float | str]]:
    # The server inherits the runner's limit; the Go load generator raises its own.
    ensure_open_files(max(HTTP_IDLE_CONNECTIONS) + 4096)
    entries = []
    server_cpus, client_cpus = http_cpu_sets()
    for conns in HTTP_IDLE_CONNECTIONS:
        load_args = ["-duration", f"{HTTP_IDLE_DURATION}s", "-concurrency", str(conns), "-rate", str(HTTP_IDLE_RATE)]
        entry: dict[str, float | str] = {"name": f"{HTTP_IDLE} ({conns:,} conns)"}
        for lang, binary in binaries.items():
            try:
                wait_for_conntrack_room(conns)
                sample = measure_http(
                    binary, load_bin, load_args, server_cpus=server_cpus, client_cpus=client_cpus,
                    timeout=HTTP_IDLE_DURATION + 120, phases=True,
                )
                entry.update({
                    f"{lang}_idle_rps": sample["requests_per_second"],
                    f"{lang}_idle_median": sample["median_ms"],
                    f"{lang}_idle_p99": sample["p99_ms"],
                    f"{lang}_idle_p999": sample["p999_ms"],
                    f"{lang}_idle_max": sample["max_ms"],
                    f"{lang}_idle_lag": sample["send_lag_p999_ms"],
                    f"{lang}_idle_rss_connected": sample["rss_connected_kib"],
                    f"{lang}_idle_rss_measured": sample["rss_measured_kib"],
                    f"{lang}_idle_rss_peak": sample["rss_kib"],
                    f"{lang}_idle_per_conn": max(0.0, sample["rss_connected_kib"] - sample["rss_baseline_kib"])
                    * 1024.0 / conns,
                })
            except (KeyError, RuntimeError) as err:
                raise RuntimeError(
                    f"{LANGUAGES[lang]} idle-connection HTTP benchmark with {conns:,} connections failed: {err}"
                ) from err
        entries.append(entry)
    return entries


def discover_benchmarks(bench_root: str) -> list[str]:
    preferred = [
        "matmul", "hashmap", "hashmap_churn", "binary_trees", "task_runtime",
        "gc_alloc", GC_PAUSE, "json", "regexp", "sort", HTTP_BENCHMARK, HTTP_IDLE,
    ]
    found = []
    for entry in sorted(os.listdir(bench_root)):
        full = os.path.join(bench_root, entry)
        if (
            os.path.isdir(full)
            and os.path.isfile(os.path.join(full, "main.baf"))
            and os.path.isfile(os.path.join(full, "main.go"))
            and (entry == GC_PAUSE or os.path.isfile(os.path.join(full, "main.rs")))
        ):
            found.extend((HTTP_BENCHMARK, HTTP_IDLE) if entry == HTTP_SERVER else (entry,))
    ordered = [b for b in preferred if b in found]
    for b in found:
        if b not in ordered:
            ordered.append(b)
    return ordered


def go_build_env() -> dict[str, str]:
    # Suppress user-configured external build caches and flags for comparable runs.
    return dict(os.environ, GOENV="off", GOFLAGS="", GOCACHEPROG="", GOTOOLCHAIN="local")


def prepare_compile_sources(bench_root: str, tmpdir: str, *, go: bool, rust: bool) -> str:
    # Edited builds must never modify the checked-out benchmark sources.
    workspace = Path(tmpdir) / "source"
    workspace.mkdir()
    shutil.copy2(Path(bench_root).parent / "baf.toml", workspace / "baf.toml")
    source_root = workspace / "benchmarks"
    shutil.copytree(bench_root, source_root, ignore=shutil.ignore_patterns("target", ".baf"))

    # Download dependency sources outside all timed runs. Artifact caches are
    # created independently for every sample below.
    if go:
        res = subprocess.run(["go", "mod", "download"], cwd=source_root, env=go_build_env(),
                             capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"Go dependency download failed:\n{res.stderr}")
    if rust:
        command = ["cargo", "fetch", "--locked", "--color", "never"]
        res = subprocess.run([*command, "--offline"], cwd=source_root, capture_output=True, text=True)
        if res.returncode != 0:
            res = subprocess.run(command, cwd=source_root, capture_output=True, text=True)
        if res.returncode != 0:
            raise RuntimeError(f"Cargo dependency download failed:\n{res.stderr}")
    return str(source_root)


def build_command(baf_compiler: str, source_root: str, name: str, lang: str, profile: str,
                  sample_dir: str) -> tuple[list[str], dict[str, str], Path]:
    env = os.environ.copy()
    output = Path(sample_dir) / "program"
    if lang == "baf":
        env["BAF_CACHE_DIR"] = os.path.join(sample_dir, "baf-cache")
        flag = "--debug" if profile == "debug" else "--optimized"
        command = [baf_compiler, "build", flag, os.path.join(source_root, name, "main.baf"), "-o", str(output)]
    elif lang == "go":
        env = go_build_env()
        env["GOCACHE"] = os.path.join(sample_dir, "go-cache")
        env["GOPROXY"] = "off"
        command = ["go", "build", "-buildvcs=false", "-mod=readonly", "-o", str(output), f"./{name}/main.go"]
    else:
        target = Path(sample_dir) / "target"
        env["CARGO_TARGET_DIR"] = str(target)
        env["CARGO_BUILD_BUILD_DIR"] = os.path.join(sample_dir, "build")
        env["RUSTC_WRAPPER"] = ""
        env["RUSTC_WORKSPACE_WRAPPER"] = ""
        env["CARGO_INCREMENTAL"] = "1" if profile == "dev" else "0"
        if profile == "release":
            rustflags = env.get("CARGO_ENCODED_RUSTFLAGS")
            if rustflags is None:
                rustflags = "\x1f".join(env.get("RUSTFLAGS", "").split())
            env["CARGO_ENCODED_RUSTFLAGS"] = "\x1f".join(
                flag for flag in (rustflags, "-Ctarget-cpu=native") if flag
            )
        feature = RUST_FEATURES.get(name)
        features = ["--features", feature] if feature else []
        command = ["cargo", "build", "--locked", "--offline", "--color", "never", "--profile", profile,
                   *features, "--bin", name]
        output = target / ("debug" if profile == "dev" else "release") / name
    return command, env, output


def timed_compile(command: list[str], env: dict[str, str], source_root: str,
                  output: Path, label: str) -> tuple[float, str]:
    # Recreate the requested executable for every measurement, even on a cache hit.
    output.unlink(missing_ok=True)
    t0 = time.perf_counter()
    res = subprocess.run(command, cwd=source_root, env=env, capture_output=True, text=True)
    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    if res.returncode != 0 or not output.is_file():
        raise RuntimeError(f"{label} build failed:\n{res.stderr}")
    return elapsed_ms, res.stderr


def edited_source(source: bytes, lang: str) -> bytes:
    # Force a real application-code change using libraries already in the benchmark.
    statement = {
        "baf": b'fmt.println("compile benchmark edit")',
        "go": b'fmt.Println("compile benchmark edit")',
        "rust": b'println!("compile benchmark edit");',
    }[lang]
    edited, count = re.subn(rb"(?m)^(?:fn|func) main\(\)[^{\n]*\{",
                            lambda match: match.group(0) + b"\n    " + statement + b"\n", source, count=1)
    if count != 1:
        raise RuntimeError(f"Could not locate the {LANGUAGES[lang]} benchmark main function.")
    return edited


def measure_compile_times(baf_compiler: str, source_root: str, name: str, tmpdir: str, runs: int,
                          *, baf_only: bool = False, keep_executables: bool = False
                          ) -> tuple[dict[str, float], dict[str, str]]:
    profiles = [("baf", "debug"), ("baf", "release")]
    if not baf_only:
        profiles.append(("go", "default"))
        if name != GC_PAUSE:
            profiles.extend((("rust", "dev"), ("rust", "release")))
    results = {}
    binaries = {}
    for lang, profile in profiles:
        extension = "rs" if lang == "rust" else lang
        source = Path(source_root) / name / f"main.{extension}"
        original = source.read_bytes()
        edited = edited_source(original, lang)
        times = {"cold": [], "edited": [], "warm": []}
        label = f"{LANGUAGES[lang]} {profile} {name}"
        for _ in range(runs):
            with tempfile.TemporaryDirectory(prefix="compile-", dir=tmpdir) as sample_dir:
                command, env, output = build_command(baf_compiler, source_root, name, lang, profile, sample_dir)
                elapsed, log = timed_compile(command, env, source_root, output, f"{label} cold")
                times["cold"].append(elapsed)
                if lang == "rust" and "Compiling baf-benchmarks" not in log:
                    raise RuntimeError(f"{label} did not compile the crate from an empty cache:\n{log}")
                original_digest = hashlib.sha256(output.read_bytes()).digest()
                if keep_executables and profile in ("release", "default"):
                    destination = os.path.join(tmpdir, f"{name}_{lang}")
                    shutil.copy2(output, destination)
                    binaries[lang] = destination

                elapsed, log = timed_compile(command, env, source_root, output, f"{label} warm")
                times["warm"].append(elapsed)
                if hashlib.sha256(output.read_bytes()).digest() != original_digest:
                    raise RuntimeError(f"{label} warm build changed the executable.")
                if lang == "rust" and "Compiling baf-benchmarks" in log:
                    raise RuntimeError(f"{label} unexpectedly recompiled the unchanged crate:\n{log}")

                try:
                    source.write_bytes(edited)
                    elapsed, log = timed_compile(command, env, source_root, output, f"{label} edited")
                    times["edited"].append(elapsed)
                    if hashlib.sha256(output.read_bytes()).digest() == original_digest:
                        raise RuntimeError(f"{label} edited build did not change the executable.")
                    if lang == "rust" and "Compiling baf-benchmarks" not in log:
                        raise RuntimeError(f"{label} did not recompile the edited crate:\n{log}")
                finally:
                    source.write_bytes(original)
        for cache_state, samples in times.items():
            results[f"{lang}_{profile}_{cache_state}"] = statistics.median(samples)
    return results, binaries


def render_compile_times(results: list[dict[str, str | float]], style: Style, *, baf_only: bool = False) -> None:
    for state, title in (("cold", "Cold Cache"), ("edited", "Edited Source, Warm Cache"),
                         ("warm", "Unchanged Source, Warm Cache")):
        dev = [("Baf (debug)", f"baf_debug_{state}")]
        release = [("Baf (optimized)", f"baf_release_{state}")]
        if not baf_only:
            dev.extend([("Go (default)", f"go_default_{state}"), ("Rust (dev)", f"rust_dev_{state}")])
            release.extend([("Go (default)", f"go_default_{state}"), ("Rust (release)", f"rust_release_{state}")])
        render_comparison(f"Compile Time — {title} (median)", results,
                          [Comparison(dev, format_ms), Comparison(release, format_ms)], style)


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
        "--compile-only", action="store_true",
        help="Measure compilation for all languages, skipping program execution.",
    )
    parser.add_argument(
        "--baf-only", action="store_true",
        help="Measure Baf compilation only (implies --compile-only).",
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
    parser.add_argument(
        "--gc-pause-mib", type=int, action="append", metavar="MIB",
        help="Retained heap size for --only gc_pause (repeatable, defaults to 16 and 256 MiB).",
    )
    args = parser.parse_args(cli_args)
    args.compile_only = args.compile_only or args.baf_only

    if args.runs < 1 or args.compile_runs < 1:
        print("Error: --runs and --compile-runs must be >= 1.", file=sys.stderr)
        return 1
    if args.gc_pause_mib and min(args.gc_pause_mib) < 1:
        parser.error("--gc-pause-mib must be positive")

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
        benchmarks = [name for name in all_benchmarks if name not in OPT_IN_BENCHMARKS]

    if not benchmarks:
        print("Error: no benchmarks found.", file=sys.stderr)
        return 1
    http_selected = HTTP_BENCHMARK in benchmarks
    http_idle_selected = HTTP_IDLE in benchmarks
    gc_selected = GC_PAUSE in benchmarks
    # Both HTTP cases share one server build, listed under the sustained case when it runs.
    comparison_benchmarks = [
        name for name in benchmarks
        if name != GC_PAUSE and not (name == HTTP_IDLE and http_selected)
    ]
    builds = [HTTP_SERVER if name in (HTTP_BENCHMARK, HTTP_IDLE) else name for name in comparison_benchmarks]

    required_tools = () if args.baf_only else ("go",)
    if comparison_benchmarks and not args.baf_only:
        required_tools += ("cargo", "rustc")
    for tool in required_tools:
        if not shutil.which(tool):
            print(f"Error: '{tool}' toolchain not found in PATH.", file=sys.stderr)
            return 1
    baf_version = subprocess.check_output([baf_compiler, "version"], text=True).strip()
    if not args.baf_only:
        go_version = subprocess.check_output(["go", "version"], text=True).strip()
    if comparison_benchmarks and not args.baf_only:
        rust_version = subprocess.check_output(["rustc", "--version"], text=True).strip()
    cpu_name = get_cpu_name()
    os_info = f"{platform.system()} {platform.machine()}"

    title = "Baf Benchmarks"
    if not args.baf_only:
        title = "Baf vs Go vs Rust Benchmarks" if comparison_benchmarks else "Baf vs Go Benchmarks"
    print(style.bold(title + (" — Compilation Only" if args.compile_only else "")))
    print(style.dim(f"  Baf:     {baf_version} (--debug / --optimized)"))
    if not args.baf_only:
        print(style.dim(f"  Go:      {go_version} (default build in both profiles)"))
    if comparison_benchmarks and not args.baf_only:
        print(style.dim(f"  Rust:    {rust_version} (dev / release with -C target-cpu=native)"))
    print(style.dim(f"  Host:    {cpu_name} ({os_info})"))
    if args.compile_only:
        print(style.dim(f"  Config:  {args.compile_runs} compile samples per profile and cache state (median)"))
    elif comparison_benchmarks:
        print(style.dim(f"  Config:  {args.runs} program exec runs (median), {args.compile_runs} compile runs (median)"))
    if gc_selected and not args.compile_only:
        print(style.dim(f"  GC pauses: {args.runs} runs per heap, {GC_PAUSE_COLLECTIONS} collections per run"))
    if http_selected and not args.compile_only:
        clients = " and ".join(f"{count:,}" for count in HTTP_CONCURRENCIES)
        print(style.dim(f"  Sustained HTTP: {clients} clients, {HTTP_DURATION}s each, one run per language"))
    if http_idle_selected and not args.compile_only:
        conns = " and ".join(f"{count:,}" for count in HTTP_IDLE_CONNECTIONS)
        print(style.dim(f"  Idle-connection HTTP: {conns} connections at {HTTP_IDLE_RATE:,} requests/s, "
                        f"{HTTP_IDLE_DURATION}s each, one run per language"))
    print()

    results = []
    gc_reports = []
    with tempfile.TemporaryDirectory(prefix="baf_bench_") as tmpdir:
        if args.compile_only or comparison_benchmarks:
            try:
                source_root = prepare_compile_sources(bench_root, tmpdir, go=not args.baf_only,
                                                      rust=bool(comparison_benchmarks) and not args.baf_only)
            except RuntimeError as err:
                print(err, file=sys.stderr)
                return 1

        if args.compile_only:
            for label in benchmarks:
                if label == HTTP_IDLE and http_selected:
                    continue
                name = HTTP_SERVER if label in (HTTP_BENCHMARK, HTTP_IDLE) else label
                print(f"▸ {label} ... ", end="", flush=True)
                try:
                    timings, _ = measure_compile_times(baf_compiler, source_root, name, tmpdir, args.compile_runs,
                                                       baf_only=args.baf_only)
                except RuntimeError as err:
                    print(style.red("FAIL"))
                    print(err, file=sys.stderr)
                    return 1
                results.append({"name": label, **timings})
                print(style.green("ok"))
            render_compile_times(results, style, baf_only=args.baf_only)
            return 0

        measure_bin = None if builds == [HTTP_SERVER] and not gc_selected else compile_measure_helper(tmpdir)

        if gc_selected:
            print(f"▸ [1/{len(benchmarks)}] {style.bold(GC_PAUSE)} ... ", end="", flush=True)
            gc_src = os.path.join(bench_root, GC_PAUSE, "main.baf")
            gc_binaries = {lang: os.path.join(tmpdir, f"{GC_PAUSE}_{lang}") for lang in ("baf", "go")}
            gc_builds = {
                "baf": [baf_compiler, "build", "--optimized", gc_src, "-o", gc_binaries["baf"]],
                "go": ["go", "build", "-buildvcs=false", "-o", gc_binaries["go"], f"./{GC_PAUSE}"],
            }
            for lang, command in gc_builds.items():
                res = subprocess.run(command, cwd=bench_root, capture_output=True, text=True)
                if res.returncode != 0:
                    print(style.red("FAIL"))
                    print(f"{LANGUAGES[lang]} build failed for {GC_PAUSE}:\n{res.stderr}", file=sys.stderr)
                    return 1
            try:
                gc_reports = measure_gc_pauses(
                    gc_binaries, args.gc_pause_mib or GC_PAUSE_HEAPS_MIB, args.runs, measure_bin,
                )
            except RuntimeError as err:
                print(style.red("FAIL"))
                print(f"{GC_PAUSE}: {err}", file=sys.stderr)
                return 1
            print(style.green("ok") + style.dim(" (retained heaps verified)"))
            if not comparison_benchmarks:
                render_gc_pauses(gc_reports, style)
                return 0

        http_load = os.path.join(tmpdir, "http_load")
        if http_selected or http_idle_selected:
            # The load generator is not part of any timed server build.
            res = subprocess.run(
                ["go", "build", "-buildvcs=false", "-o", http_load, "./http_server/load"],
                cwd=bench_root,
                env=go_build_env(),
                capture_output=True,
                text=True,
            )
            if res.returncode != 0:
                print(style.red("HTTP client build failed."), file=sys.stderr)
                print(res.stderr, file=sys.stderr)
                return 1

        for idx, (label, name) in enumerate(zip(comparison_benchmarks, builds), start=1 + int(gc_selected)):
            print(f"▸ [{idx}/{len(comparison_benchmarks) + int(gc_selected)}] {style.bold(label)} ... ",
                  end="", flush=True)
            try:
                compile_times, binaries = measure_compile_times(
                    baf_compiler, source_root, name, tmpdir, args.compile_runs, keep_executables=True,
                )
            except RuntimeError as err:
                print(style.red("FAIL"))
                print(err, file=sys.stderr)
                return 1

            sizes = {f"{lang}_size": float(os.path.getsize(binary)) for lang, binary in binaries.items()}
            execution = {}
            runtime_entries: list[dict[str, float | str]] = []
            if name == HTTP_SERVER:
                try:
                    if http_selected:
                        runtime_entries.extend(measure_http_sustained(binaries, http_load))
                    if http_idle_selected:
                        runtime_entries.extend(measure_http_idle(binaries, http_load))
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
                **compile_times,
                **sizes,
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
    render_gc_pauses(gc_reports, style)
    tables = [
        ("HTTP Requests/s", [
            Comparison(language_columns("rps"), lambda value: f"{value:,.0f}", higher_is_better=True),
        ]),
        ("HTTP Request Latency", [
            Comparison(language_columns("http_median", " median"), format_latency),
            Comparison(language_columns("http_p999", " p99.9"), format_latency),
        ]),
        ("Peak Memory RSS", [Comparison(language_columns("rss"), format_kb)]),
        (f"Idle-Connection HTTP Latency at {HTTP_IDLE_RATE:,} requests/s (from scheduled send)", [
            Comparison(language_columns("idle_median", " median"), format_latency),
            Comparison(language_columns("idle_p99", " p99"), format_latency),
            Comparison(language_columns("idle_p999", " p99.9"), format_latency),
        ]),
        ("Idle-Connection HTTP Server Memory", [
            Comparison(language_columns("idle_per_conn", " /conn"), format_bytes),
            Comparison(language_columns("idle_rss_connected", " connected"), format_kb),
            Comparison(language_columns("idle_rss_peak", " peak"), format_kb),
        ]),
        ("Idle-Connection HTTP Load Check", [
            Comparison(language_columns("idle_rps", " req/s"), lambda value: f"{value:,.0f}", higher_is_better=True),
            Comparison(language_columns("idle_lag", " client lag p99.9"), format_latency),
        ]),
        ("Binary Size", [Comparison(language_columns("size"), format_bytes)]),
    ]
    for title, comparisons in tables:
        render_comparison(title, results, comparisons, style)
    render_compile_times(results, style)

    print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
PYEOF
