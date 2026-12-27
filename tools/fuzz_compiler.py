#!/usr/bin/env python3
"""Look for miscompiled programs by comparing Baf with a C compiler.

Each seed makes one random program, in Baf and in C with the same meaning. The
program prints what its functions return and what they leave in memory, and
the debug and optimized builds of Baf have to print the same as C.

See tests/README.md for usage.
"""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import itertools
import os
from pathlib import Path
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
KEPT = ROOT / "build/fuzz"

INTS = ["u8", "i8", "u16", "i16", "u32", "i32", "u64", "i64"]
BITS = {t: int(t[1:]) for t in INTS}
ELEMENTS = 16  # of each slice; indexes are masked


def limits(t):
    if t[0] == "u":
        return 0, 2 ** BITS[t] - 1
    return -(2 ** (BITS[t] - 1)), 2 ** (BITS[t] - 1) - 1


class Generator:
    """Makes a program. Expressions and conditions are pairs of Baf and C."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.baf = []
        self.c = []
        self.names = 0
        self.vars = []  # names and types that can be read
        self.assignable = []
        self.funcs = []  # names, results and parameters of those to call
        self.slices = [
            ("s8", "u8"), ("s16", "i16"), ("s32", self.r.choice(["i32", "u32"])),
            ("s64", self.r.choice(["i64", "u64"])),
        ]

    def fresh(self):
        self.names += 1
        return f"v{self.names}"

    def emit(self, indent, baf, c):
        self.baf.append("\t" * indent + baf)
        self.c.append("\t" * indent + c)

    # Prefers small numbers, and those around the limits and powers of two.
    def number(self, t):
        r = self.r
        low, high = limits(t)
        kind = r.random()
        if kind < 0.45:
            return r.randint(max(low, -9), min(high, 20))
        if kind < 0.7:
            return r.choice([low, low + 1, high // 2, high // 2 + 1, high - 1, high])
        if kind < 0.85:
            return min(high, (1 << r.randrange(BITS[t])) - r.choice([0, 1]))
        return r.randint(low, high)

    def constant(self, t, without=()):
        value = self.number(t)
        while value in without:
            value = self.number(t)
        if value < 0:
            # C has no literal for the lowest number.
            return f"{t}({value})", f"(({t})(-{-value - 1}LL - 1))"
        return f"{t}({value})", f"(({t}){value}ULL)"

    def leaf(self, t):
        r = self.r
        same = [name for name, other in self.vars if other == t]
        if same and r.random() < 0.75:
            name = r.choice(same)
            return name, name
        if self.vars and r.random() < 0.6:
            name = r.choice(self.vars)[0]
            return f"{t}({name})", f"(({t}){name})"
        return self.constant(t)

    # Returns a divisor that is neither 0 nor -1.
    def divisor(self, t, depth):
        if self.r.random() < 0.7:
            return self.constant(t, without=(0, -1))
        baf, c = self.expr(t, depth - 2)
        return f"(({baf} & 63) | 1)", f"(({t})(({c} & 63) | 1))"

    # Returns the count of a shift, which can be the width or more.
    def count(self, t, depth):
        r = self.r
        if r.random() < 0.6:
            n = r.randrange(BITS[t])
            return f"{t}({n})", f"{n}ULL"
        baf, c = self.expr("u64", depth - 2)
        mask = r.choice([BITS[t] - 1, 127])
        return f"{t}({baf} & {mask})", f"({c} & {mask})"

    def element(self, name, depth):
        baf, c = self.expr("i64", depth)
        return f"{name}[{baf} & {ELEMENTS - 1}]", f"{name}[{c} & {ELEMENTS - 1}]"

    # Returns an expression without side effects.
    def expr(self, t, depth):
        r = self.r
        if depth <= 0 or r.random() < 0.12:
            return self.leaf(t)
        kind = r.random()
        if kind < 0.42:
            op = r.choice(["+", "+", "-", "-", "*", "&", "|", "^"])
            a, b = self.expr(t, depth - 1), self.expr(t, depth - 1)
            return f"({a[0]} {op} {b[0]})", f"(({t})({a[1]} {op} {b[1]}))"
        if kind < 0.56:
            op, func = r.choice([("<<", "SHL"), (">>", "SHR")])
            a, n = self.expr(t, depth - 1), self.count(t, depth)
            return f"({a[0]} {op} {n[0]})", f"{func}_{t}({a[1]}, {n[1]})"
        if kind < 0.66:
            op = r.choice(["/", "%"])
            a, b = self.expr(t, depth - 1), self.divisor(t, depth)
            return f"({a[0]} {op} {b[0]})", f"(({t})({a[1]} {op} {b[1]}))"
        if kind < 0.84:
            baf, c = self.expr(r.choice(INTS), depth - 1)
            return f"{t}({baf})", f"(({t}){c})"
        baf, c = self.element(r.choice(self.slices)[0], depth - 2)
        return f"{t}({baf})", f"(({t}){c})"

    def condition(self, depth):
        r = self.r
        if depth > 1 and r.random() < 0.25:
            op = r.choice(["&&", "||"])
            a, b = self.condition(depth - 1), self.condition(depth - 1)
        else:
            op = r.choice(["<", "<=", ">", ">=", "==", "!="])
            t = r.choice(INTS)
            a, b = self.expr(t, depth - 1), self.expr(t, depth - 1)
        return f"({a[0]} {op} {b[0]})", f"({a[1]} {op} {b[1]})"

    def block(self, indent, depth, in_loop, statements):
        r = self.r
        readable, assignable = len(self.vars), len(self.assignable)
        for _ in range(statements):
            kind = r.random()
            if kind < 0.2:
                self.declare(indent, r.choice(INTS))
            elif kind < 0.5:
                name, t = r.choice(self.assignable)
                baf, c = self.expr(t, 4)
                self.emit(indent, f"{name} = {baf}", f"{name} = {c};")
            elif kind < 0.65:
                name, t = r.choice(self.slices)
                place, value = self.element(name, 1), self.expr(t, 3)
                self.emit(indent, f"{place[0]} = {value[0]}", f"{place[1]} = {value[1]};")
            elif kind < 0.8 and depth > 0:
                self.branch(indent, depth, in_loop)
            elif kind < 0.92 and depth > 0:
                self.loop(indent, depth)
            elif kind < 0.95 and in_loop:
                baf, c = self.condition(2)
                leave = r.choice(["break", "continue"])
                self.emit(indent, f"if {baf} {{", f"if ({c}) {{")
                self.emit(indent + 1, leave, leave + ";")
                self.emit(indent, "}", "}")
            elif self.funcs and depth > 0 and not in_loop:
                self.call(indent)
        del self.vars[readable:]
        del self.assignable[assignable:]

    def declare(self, indent, t):
        baf, c = self.expr(t, 3)
        name = self.fresh()
        self.emit(indent, f"var {name} {t} = {baf}", f"{t} {name} = {c};")
        self.emit(indent, f"_ = {name}", f"(void){name};")
        self.vars.append((name, t))
        self.assignable.append((name, t))

    def branch(self, indent, depth, in_loop):
        r = self.r
        baf, c = self.condition(3)
        self.emit(indent, f"if {baf} {{", f"if ({c}) {{")
        self.block(indent + 1, depth - 1, in_loop, r.randint(1, 3))
        if r.random() < 0.5:
            self.emit(indent, "} else {", "} else {")
            self.block(indent + 1, depth - 1, in_loop, r.randint(1, 3))
        self.emit(indent, "}", "}")

    def loop(self, indent, depth):
        r = self.r
        i, times = self.fresh(), r.choice([1, 2, 3, 4, 7, 8, ELEMENTS, ELEMENTS, ELEMENTS, 33])
        self.emit(indent, f"for {i} := range i64({times}) {{", f"for (i64 {i} = 0; {i} < {times}; {i}++) {{")
        self.emit(indent + 1, f"_ = {i}", f"(void){i};")
        self.vars.append((i, "i64"))
        if times == ELEMENTS and r.random() < 0.6:
            # Combines whole slices, which the optimizer may do with vectors.
            to, t = r.choice(self.slices)
            source = r.choice(self.slices)[0]
            op = r.choice(["+", "-", "^", "&", "|"])
            baf, c = self.expr(t, 2)
            self.emit(indent + 1, f"{to}[{i}] = {t}({source}[{i}]) {op} {baf}",
                      f"{to}[{i}] = ({t})(({t}){source}[{i}] {op} {c});")
        else:
            self.block(indent + 1, depth - 1, True, r.randint(1, 4))
        self.vars.pop()
        self.emit(indent, "}", "}")

    def call(self, indent):
        r = self.r
        to, t = r.choice(self.assignable)
        name, _, params = r.choice(self.funcs)
        args = [(s, s) for s, _ in self.slices] + [self.expr(p, 2) for p in params]
        baf, c = (", ".join(side) for side in zip(*args))
        self.emit(indent, f"{to} = {t}({name}({baf}))", f"{to} = ({t}){name}({c});")

    def function(self, name):
        r = self.r
        params = [r.choice(INTS) for _ in range(r.randint(1, 5))]
        result = r.choice(INTS)
        self.vars = [(f"p{i}", t) for i, t in enumerate(params)]
        self.assignable = []
        if r.random() < 0.6:
            self.baf.append("@hint.no_inline()")
        baf = [f"{s} []{t}" for s, t in self.slices] + [f"{p} {t}" for p, t in self.vars]
        c = [f"{t} *{s}" for s, t in self.slices] + [f"{t} {p}" for p, t in self.vars]
        self.emit(0, f"fn {name}({', '.join(baf)}) {result} {{", f"static {result} {name}({', '.join(c)}) {{")
        t = r.choice(INTS)
        self.emit(1, f"var acc {t} = 1", f"{t} acc = 1;")
        self.vars.append(("acc", t))
        self.assignable.append(("acc", t))
        self.block(1, 3, False, r.randint(4, 9))
        baf, c = self.expr(result, 3)
        self.emit(1, f"return {baf} ^ {result}(acc)", f"return ({result})({c} ^ ({result})acc);")
        self.emit(0, "}", "}")
        self.funcs.append((name, result, params))

    def print(self, indent, value, t):
        c = '"%llu\\n", (unsigned long long)' if t[0] == "u" else '"%lld\\n", (long long)'
        self.emit(indent, f'fmt.printf("%d\\n", {value})', f"printf({c}{value});")

    def main(self):
        r = self.r
        self.emit(0, "fn main() void {", "int main(void) {")
        for name, t in self.slices:
            self.emit(1, f"{name} := make([]{t}, {ELEMENTS})", f"{t} {name}[{ELEMENTS}] = {{0}};")
        # The optimizer does not find out what x is.
        self.emit(1, "var x u64 = 88172645463325252", "u64 x = 88172645463325252ULL;")
        self.emit(1, f"for i := range i64({ELEMENTS}) {{", f"for (i64 i = 0; i < {ELEMENTS}; i++) {{")
        for name, t in self.slices:
            for shift in ("<< 13", ">> 7", "<< 17"):
                self.emit(2, f"x = x ^ (x {shift})", f"x = x ^ (x {shift});")
            self.emit(2, f"{name}[i] = {t}(x)", f"{name}[i] = ({t})x;")
        self.emit(1, "}", "}")
        for name, result, params in self.funcs:
            for _ in range(6):
                args = [(s, s) for s, _ in self.slices]
                for p in params:
                    args.append(self.constant(p) if r.random() < 0.5 else (f"{p}(x)", f"({p})x"))
                baf, c = (", ".join(side) for side in zip(*args))
                to = self.fresh()
                self.emit(1, f"{to} := {name}({baf})", f"{result} {to} = {name}({c});")
                self.print(1, to, result)
                self.emit(1, f"x = (x * 6364136223846793005) + u64({to})",
                          f"x = (x * 6364136223846793005ULL) + (u64){to};")
        for name, t in self.slices:
            self.emit(1, f"for i := range i64({ELEMENTS}) {{", f"for (i64 i = 0; i < {ELEMENTS}; i++) {{")
            self.print(2, f"{name}[i]", t)
            self.emit(1, "}", "}")
        self.emit(0, "}", "\treturn 0;\n}")

    def program(self):
        self.baf += ["import (", '\t"fmt"', '\t"hint"', ")", ""]
        self.c += ["#include <stdint.h>", "#include <stdio.h>"]
        for t in INTS:
            # Shifts by the width or more are defined in Baf.
            bits, over = BITS[t], "0" if t[0] == "u" else "(a < 0 ? -1 : 0)"
            self.c += [
                f"typedef {'u' if t[0] == 'u' else ''}int{bits}_t {t};",
                f"static inline {t} SHL_{t}({t} a, uint64_t n) {{ return n >= {bits} ? 0 : ({t})((uint64_t)a << n); }}",
                f"static inline {t} SHR_{t}({t} a, uint64_t n) {{ return n >= {bits} ? {over} : ({t})(a >> n); }}",
            ]
        for i in range(self.r.randint(4, 7)):
            self.function(f"f{i}")
        self.main()
        return "\n".join(self.baf) + "\n", "\n".join(self.c) + "\n"


def run(command, folder, seconds=60):
    """Returns the exit status, or "timeout", with the output and the errors."""
    try:
        done = subprocess.run(command, cwd=folder, capture_output=True, text=True, errors="replace", timeout=seconds)
    except subprocess.TimeoutExpired:
        return "timeout", "", ""
    return done.returncode, done.stdout, done.stderr


def build(options, folder, *flags):
    """Builds and runs p.baf. Returns None and its output, or what went wrong."""
    status, _, errors = run([options.baf, "build", *flags, "p.baf", "-o", "p"], folder)
    if status != 0:
        return f"does not build ({status}): {errors.strip()[:400]}", ""
    status, output, errors = run([str(folder / "p")], folder)
    if status != 0:
        return f"ends with {status}: {errors.strip()[:400]}", ""
    return None, output


def profiles(options):
    return [["--debug"]] + [["-O", "--cpu", cpu] for cpu in options.cpu]


def write_project(folder, baf):
    (folder / "baf.toml").write_text("name = 'fuzz'\n")
    (folder / "p.baf").write_text(baf)


def check(options, seed):
    """Returns the problems of a seed's program."""
    baf, c = Generator(seed).program()
    with tempfile.TemporaryDirectory(prefix="baf-fuzz-") as name:
        folder = Path(name)
        write_project(folder, baf)
        (folder / "p.c").write_text(c)
        status, _, errors = run([options.cc, "-w", "-O1", "-fwrapv", "p.c", "-o", "c"], folder)
        if status != 0:
            raise RuntimeError(f"seed {seed}: {options.cc} failed: {errors}")
        status, expected, _ = run([str(folder / "c")], folder)
        if status != 0:
            raise RuntimeError(f"seed {seed}: the C program ended with {status}")
        problems = []
        for flags in profiles(options):
            problem, output = build(options, folder, *flags)
            if problem is None and output != expected:
                pairs = itertools.zip_longest(output.splitlines(), expected.splitlines())
                line, (got, want) = next((i, p) for i, p in enumerate(pairs, 1) if p[0] != p[1])
                problem = f"prints {got} instead of {want} in line {line}"
            if problem is not None:
                problems.append(f"{' '.join(flags)}: {problem}")
    if problems:
        kept = KEPT / str(seed)
        shutil.rmtree(kept, ignore_errors=True)
        kept.mkdir(parents=True)
        write_project(kept, baf)
        (kept / "p.c").write_text(c)
    return problems


def search(options):
    """Checks seeds until there are enough of them or the time is up."""
    end = time.monotonic() + options.seconds if options.seconds else None
    results = Counter()

    def one(seed):
        if end is not None and time.monotonic() >= end:
            return seed, None
        return seed, check(options, seed)

    with ThreadPoolExecutor(options.jobs) as pool:
        for seed, problems in pool.map(one, range(options.seed, options.seed + options.count)):
            results["skipped" if problems is None else "failed" if problems else "passed"] += 1
            for problem in problems or []:
                print(f"seed {seed}: {problem}", flush=True)
    print(f"{results['passed']} programs passed, {results['failed']} failed", end="")
    print(f", and there was no time for {results['skipped']}" if results["skipped"] else "")
    if results["failed"]:
        print(f"The programs that failed are in {KEPT}. Make one smaller with --reduce <seed>.")
    return results["failed"] == 0 and results["passed"] > 0


class Reducer:
    """Makes a program smaller whose optimized build does not do the same as
    the debug build. That needs no C."""

    def __init__(self, options, folder):
        self.options = options
        self.folder = folder
        self.end = time.monotonic() + (options.seconds or 50)
        self.seen = {}

    def is_over(self):
        return time.monotonic() >= self.end

    def fails(self, text):
        if text not in self.seen:
            self.seen[text] = self.differs(text)
        return self.seen[text]

    def differs(self, text):
        write_project(self.folder, text)
        problem, expected = build(self.options, self.folder, "--debug")
        if problem is not None:
            return False
        return any(build(self.options, self.folder, *flags) != (None, expected)
                   for flags in profiles(self.options)[1:])

    def without_lines(self, text):
        lines = text.split("\n")
        size = max(1, len(lines) // 2)
        while size > 0:
            at = 0
            while at < len(lines) and not self.is_over():
                rest = "\n".join(lines[:at] + lines[at + size:])
                if rest.count("{") == rest.count("}") and self.fails(rest):
                    lines = rest.split("\n")
                else:
                    at += 1 if size <= 4 else size
            size //= 2
        return "\n".join(lines)

    # Replaces an if or a loop by what is in it.
    def without_blocks(self, text):
        lines = text.split("\n")
        at = 0
        while at < len(lines) and not self.is_over():
            start = re.match(r"(\t+)(if|for) .*\{$", lines[at])
            if start:
                end = next((i for i in range(at + 1, len(lines)) if lines[i].startswith(start[1] + "}")), None)
                if end is not None and lines[end] == start[1] + "}":
                    rest = lines[:at] + lines[at + 1:end] + lines[end + 1:]
                    if self.fails("\n".join(rest)):
                        lines = rest
                        continue
            at += 1
        return "\n".join(lines)

    # Yields what can take the place of the parentheses at a position, with
    # the start and end of what it replaces.
    @staticmethod
    def simpler(text, at):
        depth = 0
        end = at
        for end in range(at, len(text)):
            depth += {"(": 1, ")": -1}.get(text[end], 0)
            if depth == 0:
                break
        inner = text[at + 1:end]
        conversion = re.search(r"\b[iu]\d+$", text[:at])
        if conversion:
            if not re.fullmatch(r"-?\d+", inner):
                yield conversion.start(), end + 1, f"{conversion[0]}(1)"
                yield conversion.start(), end + 1, f"{conversion[0]}(0)"
            return
        for i, char in enumerate(inner):
            depth += {"(": 1, "[": 1, ")": -1, "]": -1}.get(char, 0)
            if depth == 0 and char == " ":
                operator = inner[i + 1:].split(" ", 1)
                if len(operator) == 2:
                    yield at, end + 1, inner[:i]
                    yield at, end + 1, operator[1]
                return

    def with_simple_expressions(self, text):
        at = text.find("(")
        while at >= 0 and not self.is_over():
            for start, end, instead in self.simpler(text, at):
                rest = text[:start] + instead + text[end:]
                if self.fails(rest):
                    text = rest
                    at = start - 1
                    break
            at = text.find("(", at + 1)
        return text

    def reduce(self, text):
        while not self.is_over():
            before = text
            text = self.with_simple_expressions(self.without_blocks(self.without_lines(text)))
            if text == before:
                break
        return text


def reduce(options):
    baf, _ = Generator(options.reduce).program()
    with tempfile.TemporaryDirectory(prefix="baf-fuzz-") as name:
        reducer = Reducer(options, Path(name))
        if not reducer.fails(baf):
            print(f"The builds of seed {options.reduce} do the same")
            return False
        small = reducer.reduce(baf)
    kept = KEPT / str(options.reduce)
    kept.mkdir(parents=True, exist_ok=True)
    path = kept / "small.baf"
    path.write_text(small)
    print(small)
    print(f"This is in {path}", file=sys.stderr)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--seed", type=int, default=0, help="the first seed (default 0)")
    parser.add_argument("--count", type=int, default=300, help="how many seeds to check (default 300)")
    parser.add_argument("--seconds", type=float, help="start no more programs after this time")
    parser.add_argument("--jobs", type=int, default=os.cpu_count(), help="programs at a time (default: the CPUs)")
    parser.add_argument("--cpu", action="append", help="a CPU for optimized builds; can be repeated (default generic)")
    parser.add_argument("--reduce", type=int, metavar="SEED", help="make the program of a seed that fails smaller")
    parser.add_argument("--baf", default=str(ROOT / "build/baf"), help="the compiler to check")
    parser.add_argument("--cc", default="cc", help="the C compiler, Clang or GCC")
    options = parser.parse_args()
    options.baf = str(Path(options.baf).resolve())
    options.cpu = options.cpu or ["generic"]
    return 0 if (reduce(options) if options.reduce is not None else search(options)) else 1


if __name__ == "__main__":
    sys.exit(main())
