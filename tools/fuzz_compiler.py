#!/usr/bin/env python3
"""Look for miscompiled programs by comparing Baf with a C compiler.

Each seed makes one random program, in Baf and in C with the same meaning. The
program prints what its functions return and what they leave in memory, and
the debug and optimized builds of Baf have to print the same as C.

C is only a second opinion. SPEC.md says what a program means, and IEEE 754 for
floating-point numbers. Where C leaves something undefined or does otherwise, the C
program has to spell out what Baf does, and Baf is never changed to be like C.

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
import struct
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
KEPT = ROOT / "build/fuzz"

INTS = ["u8", "i8", "u16", "i16", "u32", "i32", "u64", "i64"]
FLOATS = ["f32", "f64"]
BITS = {t: int(t[1:]) for t in INTS + FLOATS}
FLOAT_OPS = {"+": "ADD", "-": "SUB", "*": "MUL", "/": "DIV"}
ELEMENTS = 16  # of each slice; indexes are masked
BYTE_LITERALS = "abcxyz019 _"

# What the programs of both languages need. Strings are cut before they are
# stored, so that they do not grow without end.
BAF_START = """import (
	"fmt"
	"hint"
	"math"
)

fn bits_f64(x f64) u64 {
	if x != x {
		return 1
	}
	return math.f64_bits(x)
}

fn bits_f32(x f32) u64 {
	if x != x {
		return 1
	}
	return u64(math.f32_bits(x))
}

fn bits_str(s str) u64 {
	h := u64(len(s)) + 14695981039346656037
	for i := range len(s) {
		h = (h ^ u64(s[i])) * 1099511628211
	}
	return h
}

// Conversions of numbers that are out of range are not defined.
fn within_f32(x f32, low f32, high f32) f32 {
	if x >= low && x <= high {
		return x
	}
	return 1.0
}

fn within_f64(x f64, low f64, high f64) f64 {
	if x >= low && x <= high {
		return x
	}
	return 1.0
}

fn cut(s str) str {
	if len(s) > 40 {
		return s[:40]
	}
	return s
}

fn part(s str, from u64, count u64) str {
	n := u64(len(s))
	start := from % (n + 1)
	return s[i64(start):i64(start + count % (n - start + 1))]
}

fn byte_at(s str, at u64) u8 {
	if len(s) == 0 {
		return 0
	}
	return s[i64(at % u64(len(s)))]
}
"""

C_START = """#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef float f32;
typedef double f64;
typedef struct { const uint8_t *data; int64_t len; } str;
static uint64_t bits_f64(f64 x) { uint64_t n; if (x != x) return 1; memcpy(&n, &x, 8); return n; }
static uint64_t bits_f32(f32 x) { uint32_t n; if (x != x) return 1; memcpy(&n, &x, 4); return n; }
static uint64_t bits_str(str s) {
	uint64_t h = (uint64_t)s.len + 14695981039346656037ULL;
	for (int64_t i = 0; i < s.len; i++) h = (h ^ s.data[i]) * 1099511628211ULL;
	return h;
}
static f32 within_f32(f32 x, f32 low, f32 high) { return x >= low && x <= high ? x : 1; }
static f64 within_f64(f64 x, f64 low, f64 high) { return x >= low && x <= high ? x : 1; }
static str copied(const void *data, int64_t len) {
	uint8_t *to = malloc(len + 1);
	if (!to) abort();
	memcpy(to, data, len);
	return (str){to, len};
}
static str joined(str a, str b) {
	uint8_t *to = malloc(a.len + b.len + 1);
	if (!to) abort();
	if (a.len) memcpy(to, a.data, a.len);
	if (b.len) memcpy(to + a.len, b.data, b.len);
	return (str){to, a.len + b.len};
}
static int compared(str a, str b) {
	int64_t n = a.len < b.len ? a.len : b.len;
	int order = n ? memcmp(a.data, b.data, n) : 0;
	return order ? order : (a.len > b.len) - (a.len < b.len);
}
static str cut(str s) { return s.len > 40 ? (str){s.data, 40} : s; }
static str part(str s, uint64_t from, uint64_t count) {
	uint64_t start = from % ((uint64_t)s.len + 1);
	return (str){s.data + start, (int64_t)(count % ((uint64_t)s.len - start + 1))};
}
static uint8_t byte_at(str s, uint64_t at) { return s.len ? s.data[at % (uint64_t)s.len] : 0; }
"""


def limits(t):
    if t[0] == "u":
        return 0, 2 ** BITS[t] - 1
    return -(2 ** (BITS[t] - 1)), 2 ** (BITS[t] - 1) - 1


def as_f32(x):
    return struct.unpack("f", struct.pack("f", x))[0]


# Returns the limits of an integer type that a floating-point type can hold.
def float_limits(t, source):
    low, high = limits(t)
    digits = 24 if source == "f32" else 53
    extra = max(0, high.bit_length() - digits)
    return float(low), float(high >> extra << extra)


class Generator:
    """Makes a program. Places, expressions and conditions are pairs of Baf and C.

    Types are named as in Baf: numbers, str, the structs S0, S1, ..., and
    pointers to structs, such as *S0."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.lines = []  # pairs of lines; None if only one of the languages has it
        self.names = 0
        self.structs = {}  # the names, types and lengths of fields; 0 if they are no arrays
        self.vars = []  # places that can be read, with their types
        self.assignable = []  # those that can be assigned to
        self.funcs = []  # names, results, slices and parameters of those to call
        self.probes = []  # names, results and types of both parameters
        self.all_slices = []  # names and types of elements
        self.slices = []  # those that the function has
        self.texts = self.similar_texts()

    # Returns strings that differ in one byte or in length, so that comparisons
    # are not decided by the first byte.
    def similar_texts(self):
        r = self.r
        texts = [""]
        for length in r.sample([1, 2, 3, 4, 5, 7, 8, 9, 12, 16, 17, 33], 2):
            text = "".join(r.choice(BYTE_LITERALS) for _ in range(length))
            at = r.randrange(length)
            texts += [text, text[:-1], text[:-1] + "Q", text[:at] + "Q" + text[at + 1:]]
        return texts

    def fresh(self):
        self.names += 1
        return f"v{self.names}"

    def emit(self, indent, baf, c):
        self.lines.append(("\t" * indent + baf, "\t" * indent + c))

    def only_baf(self, *lines):
        self.lines += [(line, None) for line in lines]

    def only_c(self, *lines):
        self.lines += [(None, line) for line in lines]

    def scalar(self):
        kind = self.r.random()
        if kind < 0.68:
            return self.r.choice(INTS)
        return self.r.choice(FLOATS) if kind < 0.86 else "str"

    def any_type(self):
        return self.r.choice(list(self.structs)) if self.r.random() < 0.2 else self.scalar()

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
        if t in FLOATS:
            return self.float_constant(t)
        if t == "str":
            text = self.r.choice(self.texts)
            return f'"{text}"', f'((str){{(const uint8_t *)"{text}", {len(text)}}})'
        value = self.number(t)
        while value in without:
            value = self.number(t)
        return self.number_pair(t, value)

    @staticmethod
    def number_pair(t, value):
        if value < 0:
            # C has no literal for the lowest number.
            return f"{t}({value})", f"(({t})(-{-value - 1}LL - 1))"
        return f"{t}({value})", f"(({t}){value}ULL)"

    def float_constant(self, t):
        r = self.r
        kind = r.random()
        if kind < 0.5:
            value = r.choice([0.0, -0.0, 0.0, -0.0, 0.5, 1.0, -1.0, 2.0, 3.0, 10.0, -7.25, 255.0, 256.0])
        elif kind < 0.55:
            # Baf has no literals for these.
            baf, c = r.choice([("1.0", "INFINITY"), ("-1.0", "-INFINITY"), ("0.0", "NAN")])
            return f"({t}({baf}) / {t}(0.0))", f"(({t}){c})"
        elif kind < 0.7:
            value = float(r.choice([1, -1]) * (2 ** r.choice([7, 8, 15, 16, 23, 24, 31, 32, 52, 53, 63, 64]) - r.choice([0, 1])))
        elif kind < 0.8:
            value = r.choice([1e-45, 1.1754943508222875e-38, 3.4028234663852886e+38] if t == "f32" else
                             [5e-324, 2.2250738585072014e-308, 1.7976931348623157e+308, 3.5e+38])
        else:
            value = r.uniform(-1000, 1000) * 10.0 ** r.randint(-6, 6)
        if t == "f32":
            value = as_f32(value)
        return f"{t}({value!r})", f"(({t}){value!r})"

    # Reads a variable, or a field of one.
    def leaf(self, t):
        r = self.r
        same = [place for place, other in self.vars if other == t]
        if same and r.random() < 0.8:
            return r.choice(same)
        if t in self.structs:
            return self.struct_literal(t, 0)
        numbers = [(place, other) for place, other in self.vars if other in BITS]
        if t != "str" and numbers and r.random() < 0.6:
            place, source = r.choice(numbers)
            return self.converted(t, place, source)
        return self.constant(t)

    def converted(self, t, value, source):
        baf, c = value
        if source in FLOATS and t in INTS:
            low, high = float_limits(t, source)
            baf = f"within_{source}({baf}, {low!r}, {high!r})"
            c = f"within_{source}({c}, {low!r}, {high!r})"
        return f"{t}({baf})", f"(({t}){c})"

    # Returns a divisor that is neither 0 nor -1.
    def divisor(self, t, depth):
        if self.r.random() < 0.7:
            return self.constant(t, without=(0, -1))
        baf, c = self.expr(t, depth - 2)
        return f"(({baf} & 63) | 1)", f"(({t})(({c} & 63) | 1))"

    # Returns the second operand of an operation, often one that rules of the
    # optimizer look for.
    def operand(self, t, depth):
        r = self.r
        if r.random() >= 0.2:
            return self.expr(t, depth)
        if t in FLOATS:
            value = r.choice([0.0, -0.0, 1.0, -1.0, 2.0, 0.5])
            return f"{t}({value})", f"(({t}){value})"
        low, high = limits(t)
        return self.number_pair(t, r.choice([0, 1, 2, low, high, high - 1, high if t[0] == "u" else -1]))

    # Returns the count of a shift, which can be the width or more.
    def count(self, t, depth):
        r = self.r
        if r.random() < 0.6:
            n = r.randrange(BITS[t])
            return f"{t}({n})", f"{n}ULL"
        baf, c = self.expr("u64", depth - 2)
        mask = r.choice([BITS[t] - 1, 127])
        return f"{t}({baf} & {mask})", f"({c} & {mask})"

    def element(self, name, depth, length=ELEMENTS):
        baf, c = self.expr("i64", depth)
        return f"{name[0]}[{baf} & {length - 1}]", f"{name[1]}[{c} & {length - 1}]"

    # Returns what is in memory at an index that is computed, with its type, or
    # None if the function has no slices and arrays that fit.
    def indexed(self, depth, wanted):
        choices = [((name, name), t, ELEMENTS) for name, t in self.slices if wanted(t)]
        for place, t in self.vars:
            for name, field, length in self.structs.get(t, []):
                if length > 0 and wanted(field):
                    choices.append(((f"{place[0]}.{name}", f"{place[1]}.{name}"), field, length))
        for name, t in self.slices:
            for field_name, field, length in self.structs.get(t, []):
                if length == 0 and wanted(field):
                    choices.append(((name, name, field_name), field, ELEMENTS))
        if not choices:
            return None
        base, t, length = self.r.choice(choices)
        baf, c = self.element(base, depth, length)
        if len(base) == 3:
            baf, c = f"{baf}.{base[2]}", f"{c}.{base[2]}"
        return (baf, c), t

    # Returns an expression without side effects.
    def expr(self, t, depth):
        if depth <= 0 or self.r.random() < 0.12:
            return self.leaf(t)
        if t in self.structs:
            return self.struct_expr(t, depth)
        if t == "str":
            return self.str_expr(depth)
        if t in FLOATS:
            return self.float_expr(t, depth)
        return self.int_expr(t, depth)

    def int_expr(self, t, depth):
        r = self.r
        kind = r.random()
        if kind < 0.4:
            op = r.choice(["+", "+", "-", "-", "*", "&", "|", "^"])
            a, b = self.expr(t, depth - 1), self.operand(t, depth - 1)
            if r.random() < 0.3:
                a, b = b, a
            return f"({a[0]} {op} {b[0]})", f"(({t})({a[1]} {op} {b[1]}))"
        if kind < 0.42:
            baf, c = self.expr(t, depth - 1)
            return f"(-({baf}))", f"(({t})(-({c})))"
        if kind < 0.54:
            op, func = r.choice([("<<", "SHL"), (">>", "SHR")])
            a, n = self.expr(t, depth - 1), self.count(t, depth)
            return f"({a[0]} {op} {n[0]})", f"{func}_{t}({a[1]}, {n[1]})"
        if kind < 0.63:
            op = r.choice(["/", "%"])
            a, b = self.expr(t, depth - 1), self.divisor(t, depth)
            return f"({a[0]} {op} {b[0]})", f"(({t})({a[1]} {op} {b[1]}))"
        if kind < 0.77:
            source = r.choice(INTS)
            return self.converted(t, self.expr(source, depth - 1), source)
        if kind < 0.82:
            source = r.choice(FLOATS)
            return self.converted(t, self.expr(source, depth - 1), source)
        if kind < 0.87:
            baf, c = self.expr("str", depth - 1)
            if r.random() < 0.4:
                return f"{t}(len({baf}))", f"(({t})({c}).len)"
            at = self.expr("u64", depth - 2)
            return f"{t}(byte_at({baf}, {at[0]}))", f"(({t})byte_at({c}, {at[1]}))"
        found = self.indexed(depth - 2, lambda other: other in BITS)
        return self.converted(t, *found) if found else self.leaf(t)

    # Changes a number if a condition holds.
    def test(self, indent):
        places = [(place, t) for place, t in self.assignable if t in INTS]
        if places:
            (place, t), condition = self.r.choice(places), self.condition(1)
            bit = self.r.randrange(BITS[t] - 1)
            self.emit(indent, f"if {condition[0]} {{", f"if ({condition[1]}) {{")
            self.emit(indent + 1, f"{place[0]} ^= {1 << bit}", f"{place[1]} ^= ({t}){1 << bit}ULL;")
            self.emit(indent, "}", "}")

    @staticmethod
    def float_operation(t, op, a, b):
        return f"{FLOAT_OPS[op]}_{t}({a}, {b})"

    def float_expr(self, t, depth):
        r = self.r
        kind = r.random()
        if kind < 0.55:
            op = r.choice(["+", "+", "-", "-", "*", "*", "/"])
            a, b = self.expr(t, depth - 1), self.operand(t, depth - 1)
            if r.random() < 0.3:
                a, b = b, a
            return f"({a[0]} {op} {b[0]})", self.float_operation(t, op, a[1], b[1])
        if kind < 0.6:
            baf, c = self.expr(t, depth - 1)
            return f"(-({baf}))", f"(-({c}))"
        if kind < 0.7:
            baf, c = self.expr(t, depth - 1)
            name = r.choice(["sqrt", "floor", "ceil", "trunc", "round", "abs"])
            c_name = {"abs": "fabs"}.get(name, name) + ("f" if t == "f32" else "")
            return f"math.{name}({baf})", f"{c_name}({c})"
        if kind < 0.85:
            source = r.choice(INTS + FLOATS)
            return self.converted(t, self.expr(source, depth - 1), source)
        found = self.indexed(depth - 2, lambda other: other in BITS)
        return self.converted(t, *found) if found else self.leaf(t)

    def str_expr(self, depth):
        r = self.r
        kind = r.random()
        if kind < 0.35:
            a, b = self.expr("str", depth - 1), self.expr("str", depth - 1)
            return f"({a[0]} + {b[0]})", f"joined({a[1]}, {b[1]})"
        if kind < 0.65:
            s, a, b = self.expr("str", depth - 1), self.expr("u64", depth - 2), self.expr("u64", depth - 2)
            return tuple(f"part({s[i]}, {a[i]}, {b[i]})" for i in range(2))
        if kind < 0.8 and ("s8", "u8") in self.slices:
            start = r.randrange(ELEMENTS + 1)
            end = r.randint(start, ELEMENTS)
            return f"str(s8[{start}:{end}])", f"copied(s8 + {start}, {end - start})"
        found = self.indexed(depth - 2, lambda other: other == "str")
        return found[0] if found else self.leaf("str")

    def struct_expr(self, t, depth):
        if self.r.random() < 0.5:
            return self.struct_literal(t, depth - 1)
        found = self.indexed(depth - 2, lambda other: other == t)
        return found[0] if found else self.leaf(t)

    # Leaves out some fields, which are zero then.
    def struct_literal(self, t, depth):
        baf, c = [], []
        for name, field, length in self.structs[t]:
            if self.r.random() < 0.25:
                continue
            values = [self.expr(field, min(depth, 2)) for _ in range(max(1, length))]
            values = [self.stored(field, value) for value in values]
            if length > 0:
                values = [(f"[{length}]{field}{{{', '.join(v[0] for v in values)}}}",
                           f"{{{', '.join(v[1] for v in values)}}}")]
            baf.append(f"{name}: {values[0][0]}")
            c.append(f".{name} = {values[0][1]}")
        return f"{t}{{{', '.join(baf)}}}", f"(({t}){{{', '.join(c) or '0'}}})"

    def stored(self, t, value):
        return (f"cut({value[0]})", f"cut({value[1]})") if t == "str" else value

    def condition(self, depth):
        r = self.r
        kind = r.random()
        if depth > 1 and kind < 0.25:
            op = r.choice(["&&", "||"])
            a, b = self.condition(depth - 1), self.condition(depth - 1)
            return f"({a[0]} {op} {b[0]})", f"({a[1]} {op} {b[1]})"
        strings = [place for place, t in self.vars if t == "str"]
        if strings and kind < 0.3:
            # The check of the index is not needed.
            place, i, byte = r.choice(strings), r.randrange(6), ord(r.choice(BYTE_LITERALS))
            return (f"(len({place[0]}) > {i} && {place[0]}[{i}] == {byte})",
                    f"({place[1]}.len > {i} && {place[1]}.data[{i}] == {byte})")
        t = self.any_type()
        op = r.choice(["==", "!="] if t in self.structs else ["<", "<=", ">", ">=", "==", "!="])
        a, b = self.expr(t, depth - 1), self.operand(t, depth - 1) if t in BITS else self.expr(t, depth - 1)
        if t == "str" and r.random() < 0.6:
            a, b = self.leaf(t), self.constant(t)
        if t in self.structs:
            # A literal in a condition needs parentheses.
            return f"(({a[0]}) {op} ({b[0]}))", f"({'!' if op == '!=' else ''}EQ_{t}({a[1]}, {b[1]}))"
        if t == "str":
            return f"({a[0]} {op} {b[0]})", f"(compared({a[1]}, {b[1]}) {op} 0)"
        return f"({a[0]} {op} {b[0]})", f"({a[1]} {op} {b[1]})"

    # Makes a place known, with the fields in it.
    def add_place(self, place, t, can_assign=True):
        self.vars.append((place, t))
        if can_assign:
            self.assignable.append((place, t))
        for name, field, length in self.structs.get(t, []):
            inner = f"{place[0]}.{name}", f"{place[1]}.{name}"
            if length == 0:
                self.add_place(inner, field, can_assign)
            for i in range(length):
                self.add_place((f"{inner[0]}[{i}]", f"{inner[1]}[{i}]"), field, can_assign)

    def assign(self, indent, place, t, depth):
        baf, c = self.stored(t, self.expr(t, depth))
        self.emit(indent, f"{place[0]} = {baf}", f"{place[1]} = {c};")

    def block(self, indent, depth, in_loop, statements):
        r = self.r
        readable, assignable = len(self.vars), len(self.assignable)
        for _ in range(statements):
            kind = r.random()
            if kind < 0.2:
                self.declare(indent, self.any_type())
            elif kind < 0.42:
                self.assign(indent, *r.choice(self.assignable), 4)
            elif kind < 0.55:
                self.test(indent)
            elif kind < 0.66:
                found = self.indexed(1, lambda other: True)
                if found:
                    self.assign(indent, *found, 3)
            elif kind < 0.78 and depth > 0:
                self.branch(indent, depth, in_loop)
            elif kind < 0.89 and depth > 0:
                self.loop(indent, depth)
            elif kind < 0.92 and depth > 0:
                self.loop_over_string(indent)
            elif kind < 0.94 and in_loop:
                baf, c = self.condition(2)
                leave = r.choice(["break", "continue"])
                self.emit(indent, f"if {baf} {{", f"if ({c}) {{")
                self.emit(indent + 1, leave, leave + ";")
                self.emit(indent, "}", "}")
            elif depth > 0 and not in_loop:
                self.call(indent)
        del self.vars[readable:]
        del self.assignable[assignable:]

    def declare(self, indent, t):
        baf, c = self.stored(t, self.expr(t, 3))
        name = self.fresh()
        self.emit(indent, f"var {name} {t} = {baf}", f"{t} {name} = {c};")
        self.emit(indent, f"_ = {name}", f"(void){name};")
        self.add_place((name, name), t)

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
        self.vars.append(((i, i), "i64"))
        numbers = [s for s in self.slices if s[1] in BITS]
        if times == ELEMENTS and numbers and r.random() < 0.6:
            # Combines whole slices, which the optimizer may do with vectors.
            (to, t), (source, other) = r.choice(numbers), r.choice(numbers)
            op = r.choice(["+", "-", "*", "/"] if t in FLOATS else ["+", "-", "^", "&", "|"])
            a, b = self.converted(t, (f"{source}[{i}]",) * 2, other), self.expr(t, 2)
            c = f"({t})({a[1]} {op} {b[1]})" if t in INTS else self.float_operation(t, op, a[1], b[1])
            self.emit(indent + 1, f"{to}[{i}] = {a[0]} {op} {b[0]}", f"{to}[{i}] = {c};")
        else:
            self.block(indent + 1, depth - 1, True, r.randint(1, 4))
        self.vars.pop()
        self.emit(indent, "}", "}")

    # Reads each byte of a string that does not change meanwhile.
    def loop_over_string(self, indent):
        r = self.r
        strings = [place for place, t in self.vars if t == "str"]
        numbers = [(place, t) for place, t in self.assignable if t in INTS]
        if not strings or not numbers:
            return
        s, (to, t), i = r.choice(strings), r.choice(numbers), self.fresh()
        factor = self.constant(t)
        self.emit(indent, f"for {i} := range len({s[0]}) {{", f"for (i64 {i} = 0; {i} < {s[1]}.len; {i}++) {{")
        self.emit(indent + 1, f"{to[0]} = ({to[0]} * {factor[0]}) + {t}({s[0]}[{i}])",
                  f"{to[1]} = ({t})(({t})({to[1]} * {factor[1]}) + ({t}){s[1]}.data[{i}]);")
        self.emit(indent, "}", "}")

    # Returns the address of a struct. More than one pointer can be to the same.
    def address(self, t):
        places = [place for place, other in self.assignable if other == t]
        found = self.indexed(1, lambda other: other == t)
        if found:
            places.append(found[0])
        if not places:
            return None
        baf, c = self.r.choice(places)
        return f"&{baf}", f"&{c}"

    def arguments(self, slices, params, value):
        args = [(name, name) for name, _ in slices]
        for t in params:
            args.append(self.address(t[1:]) if t[0] == "*" else self.stored(t, value(t)))
        return None if None in args else [", ".join(side) for side in zip(*args)] or ["", ""]

    def call(self, indent):
        r = self.r
        funcs = [f for f in self.funcs if all(s in self.slices for s in f[2])]
        if not funcs:
            return
        name, result, slices, params = r.choice(funcs)
        args = self.arguments(slices, params, lambda t: self.expr(t, 2))
        places = [(place, t) for place, t in self.assignable if t == result or t in BITS and result in BITS]
        if args is None or not places:
            return
        place, t = r.choice(places)
        baf, c = f"{name}({args[0]})", f"{name}({args[1]})"
        if t != result:
            baf, c = self.converted(t, (baf, c), result)
        self.emit(indent, f"{place[0]} = {baf}", f"{place[1]} = {c};")

    def function(self, name):
        r = self.r
        params = []
        for _ in range(r.randint(1, 5)):
            params.append("*" + r.choice(list(self.structs)) if r.random() < 0.15 else self.any_type())
        result = self.any_type()
        self.slices = [s for s in self.all_slices if r.random() < 0.6]
        self.vars, self.assignable = [], []
        if r.random() < 0.6:
            self.only_baf("@hint.no_inline()")
        baf = [f"{s} []{t}" for s, t in self.slices] + [f"p{i} {t}" for i, t in enumerate(params)]
        c = [f"{t} *{s}" for s, t in self.slices]
        for i, t in enumerate(params):
            is_pointer = t[0] == "*"
            c.append(f"{t[1:]} *p{i}" if is_pointer else f"{t} p{i}")
            self.add_place((f"p{i}", f"(*p{i})" if is_pointer else f"p{i}"), t.lstrip("*"))
            if is_pointer:
                # Baf reads fields through a pointer like those of a struct.
                for places in self.vars, self.assignable:
                    places[:] = [((f"(*p{i})" if p[0] == f"p{i}" else p[0], p[1]), u) for p, u in places]
        self.emit(0, f"fn {name}({', '.join(baf)}) {result} {{", f"static {result} {name}({', '.join(c)}) {{")
        t = r.choice(INTS)
        self.emit(1, f"var acc {t} = 1", f"{t} acc = 1;")
        self.add_place(("acc", "acc"), t)
        self.block(1, 3, False, r.randint(4, 9))
        baf, c = self.expr(result, 3)
        if result in INTS:
            baf, c = f"{baf} ^ {result}(acc)", f"({result})({c} ^ ({result})acc)"
        else:
            baf, c = self.stored(result, (baf, c))
        self.emit(1, f"return {baf}", f"return {c};")
        self.emit(0, "}", "}")
        self.funcs.append((name, result, self.slices, params))

    # Makes a function of a few operations. main calls it with special values and
    # prints each result, so that nothing hides a wrong one.
    def probe(self, name):
        r = self.r
        t = self.scalar()
        self.vars = [(("p0", "p0"), t), (("p1", "p1"), t)]
        self.assignable, self.slices = [], []
        is_test = r.random() < 0.4
        result = "u8" if is_test else t if r.random() < 0.5 else self.scalar()
        self.only_baf("@hint.no_inline()")
        self.emit(0, f"fn {name}(p0 {t}, p1 {t}) {result} {{", f"static {result} {name}({t} p0, {t} p1) {{")
        if is_test:
            baf, c = self.condition(r.choice([1, 2]))
            self.emit(1, f"if {baf} {{", f"if ({c}) {{")
            self.emit(2, "return 1", "return 1;")
            self.emit(1, "}", "}")
            self.emit(1, "return 0", "return 0;")
        else:
            if t in BITS and result in BITS:
                value = self.expr(t, r.choice([1, 2]))
                baf, c = value if t == result else self.converted(result, value, t)
            else:
                baf, c = self.expr(result, 2)
            self.emit(1, f"return {baf}", f"return {c};")
        self.emit(0, "}", "}")
        self.probes.append((name, result, t))

    # Returns a number that tells values apart.
    @staticmethod
    def bits(value, t):
        return (f"u64({value})", f"((u64){value})") if t in INTS else (f"bits_{t}({value})",) * 2

    def print(self, indent, value, t):
        if t in INTS:
            c = '"%llu\\n", (unsigned long long)' if t[0] == "u" else '"%lld\\n", (long long)'
            self.emit(indent, f'fmt.printf("%d\\n", {value})', f"printf({c}{value});")
        else:
            baf, c = self.bits(value, t)
            self.emit(indent, f'fmt.printf("%d\\n", {baf})', f'printf("%llu\\n", (unsigned long long){c});')

    def struct_type(self, name):
        r = self.r
        fields = []
        for i in range(r.choice([1, 2, 2, 3, 3, 4, 6])):
            t = r.choice(list(self.structs)) if self.structs and r.random() < 0.2 else self.scalar()
            fields.append((f"{'abcdef'[i]}", t, r.choice([2, 4]) if t in BITS and r.random() < 0.15 else 0))
        self.structs[name] = fields
        self.emit(0, f"type {name} struct {{", "typedef struct {")
        for n, t, length in fields:
            size = f"[{length}]" if length else ""
            self.emit(1, f"{n} {size}{t}", f"{t} {n}{size};")
        self.emit(0, "}", f"}} {name};")
        self.only_baf("")
        self.emit(0, f"fn bits_{name}(v {name}) u64 {{", f"static u64 bits_{name}({name} v) {{")
        self.emit(1, "h := u64(7)", "u64 h = 7;")
        equal = []
        for n, t, length in fields:
            for at in [f"[{i}]" for i in range(length)] or [""]:
                baf, c = self.bits(f"v.{n}{at}", t)
                self.emit(1, f"h = (h ^ {baf}) * 1099511628211", f"h = (h ^ {c}) * 1099511628211ULL;")
                a, b = f"a.{n}{at}", f"b.{n}{at}"
                equal.append(f"EQ_{t}({a}, {b})" if t in self.structs else
                             f"compared({a}, {b}) == 0" if t == "str" else f"{a} == {b}")
        self.emit(1, "return h", "return h;")
        self.emit(0, "}", "}")
        self.only_baf("")
        self.only_c(f"static int EQ_{name}({name} a, {name} b) {{ return {' && '.join(equal)}; }}")

    def main(self):
        r = self.r
        self.slices = self.all_slices
        self.emit(0, "fn main() void {", "int main(void) {")
        for name, t in self.slices:
            self.emit(1, f"{name} := make([]{t}, {ELEMENTS})", f"static {t} {name}[{ELEMENTS}];")
        # The optimizer does not find out what x is.
        self.emit(1, "var x u64 = 88172645463325252", "u64 x = 88172645463325252ULL;")
        self.vars, self.assignable = [(("x", "x"), "u64")], []
        self.emit(1, f"for i := range i64({ELEMENTS}) {{", f"for (i64 i = 0; i < {ELEMENTS}; i++) {{")
        for name, t in self.slices:
            for shift in ("<< 13", ">> 7", "<< 17"):
                self.emit(2, f"x = x ^ (x {shift})", f"x = x ^ (x {shift});")
            if t in INTS:
                baf, c = f"{t}(x)", f"({t})x"
            elif t in FLOATS:
                # Numbers of different sizes; some are special.
                baf, c = f"{t}(i64(x) >> i64(x & 63)) / 16.0", f"({t})((i64)x >> (x & 63)) / 16"
            else:
                baf, c = self.struct_literal(t, 2)
            self.emit(2, f"{name}[i] = {baf}", f"{name}[i] = {c};")
            if t in FLOATS:
                for _ in range(3):
                    baf, c = self.float_constant(t)
                    self.emit(2, f"{name}[i64(x >> 60)] = {baf}", f"{name}[x >> 60] = {c};")
                    self.emit(2, "x = x * 6364136223846793005", "x = x * 6364136223846793005ULL;")
        self.emit(1, "}", "}")

        def value(t):
            if r.random() < 0.5 and t not in self.structs:
                return self.constant(t)
            if t in INTS:
                return f"{t}(x)", f"({t})x"
            return self.expr(t, 2)

        for name, result, slices, params in self.funcs:
            for _ in range(6):
                args = self.arguments(slices, params, value)
                if args is None:
                    continue
                to = self.fresh()
                self.emit(1, f"{to} := {name}({args[0]})", f"{result} {to} = {name}({args[1]});")
                self.print(1, to, result)
                baf, c = self.bits(to, result)
                self.emit(1, f"x = (x * 6364136223846793005) + {baf}", f"x = (x * 6364136223846793005ULL) + {c};")
                if result not in BITS and r.random() < 0.5:
                    self.add_place((to, to), result)
        for name, result, t in self.probes:
            for _ in range(8):
                a, b = self.constant(t), self.constant(t)
                to = self.fresh()
                self.emit(1, f"{to} := {name}({a[0]}, {b[0]})", f"{result} {to} = {name}({a[1]}, {b[1]});")
                self.print(1, to, result)
        for name, t in self.slices:
            self.emit(1, f"for i := range i64({ELEMENTS}) {{", f"for (i64 i = 0; i < {ELEMENTS}; i++) {{")
            self.print(2, f"{name}[i]", t)
            self.emit(1, "}", "}")
        self.only_c("\treturn 0;")
        self.emit(0, "}", "}")

    # Returns the pairs of lines of the program.
    def program(self):
        r = self.r
        self.only_baf(*BAF_START.split("\n"))
        self.only_c(*C_START.split("\n"))
        for t in INTS:
            # Shifts by the width or more are defined in Baf.
            bits, over = BITS[t], "0" if t[0] == "u" else "(a < 0 ? -1 : 0)"
            self.only_c(
                f"typedef {'u' if t[0] == 'u' else ''}int{bits}_t {t};",
                f"static inline {t} SHL_{t}({t} a, uint64_t n) {{ return n >= {bits} ? 0 : ({t})((uint64_t)a << n); }}",
                f"static inline {t} SHR_{t}({t} a, uint64_t n) {{ return n >= {bits} ? {over} : ({t})(a >> n); }}",
            )
        for t in FLOATS:
            # Functions of their own keep C compilers from simplifying. GCC 16 makes
            # -x of 0.0 - x if x was an integer, and Clang 23 can lose a NaN.
            self.only_c(*(f"static {t} {name}_{t}({t} a, {t} b) {{ return a {op} b; }}" for op, name in FLOAT_OPS.items()))
        for i in range(r.randint(1, 4)):
            self.struct_type(f"S{i}")
        self.all_slices = [
            ("s8", "u8"), ("s16", "i16"), ("s32", r.choice(["i32", "u32"])), ("s64", r.choice(["i64", "u64"])),
            ("sf32", "f32"), ("sf64", "f64"), ("ss", r.choice(list(self.structs))),
        ]
        for i in range(r.randint(4, 8)):
            self.function(f"f{i}")
        for i in range(10):
            self.probe(f"probe{i}")
        self.main()
        return self.lines


def source(lines, language):
    """Returns the source of a program, in Baf (0) or C (1)."""
    return "\n".join(line[language] for line in lines if line[language] is not None) + "\n"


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


def build_c(options, folder):
    """Builds and runs p.c, like build. Without optimizations, C compilers have fewer
    bugs of their own."""
    status, _, errors = run([options.cc, "-w", "-O0", "-fwrapv", "-ffp-contract=off", "p.c", "-o", "c", "-lm"], folder)
    if status != 0:
        return f"does not build with {options.cc}: {errors.strip()[:400]}", ""
    status, output, _ = run([str(folder / "c")], folder)
    return (f"ends with {status} in C", "") if status != 0 else (None, output)


def profiles(options):
    return [["--debug"]] + [["-O", "--cpu", cpu] for cpu in options.cpu]


def write_project(folder, lines):
    (folder / "baf.toml").write_text("name = 'fuzz'\n")
    (folder / "p.baf").write_text(source(lines, 0))
    (folder / "p.c").write_text(source(lines, 1))


def check(options, seed):
    """Returns the problems of a seed's program."""
    lines = Generator(seed).program()
    with tempfile.TemporaryDirectory(prefix="baf-fuzz-") as name:
        folder = Path(name)
        write_project(folder, lines)
        problem, expected = build_c(options, folder)
        if problem is not None:
            raise RuntimeError(f"seed {seed}: {problem}")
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
        write_project(kept, lines)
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
    """Makes a program smaller. Where the debug and optimized builds differ, it needs
    no C and simplifies expressions too. Otherwise it only removes lines, from the Baf
    and the C program together, as long as Baf does not do what C does."""

    def __init__(self, options, pool, with_c):
        self.options = options
        self.pool = pool
        self.with_c = with_c
        self.end = time.monotonic() + (options.seconds or 50)
        self.passing = set()
        self.flags = profiles(options) if with_c else profiles(options)[1:]

    def is_over(self):
        return time.monotonic() >= self.end

    def fails(self, lines):
        with tempfile.TemporaryDirectory(prefix="baf-fuzz-") as name:
            folder = Path(name)
            write_project(folder, lines)
            if self.with_c:
                problem, expected = build_c(self.options, folder)
            else:
                problem, expected = build(self.options, folder, "--debug")
            if problem is not None:
                return False
            for flags in self.flags:
                result = build(self.options, folder, *flags)
                # An error of the compiler may only come from what was removed.
                if result != (None, expected) and not (result[0] or "").startswith("does not build (1)"):
                    # One build that is wrong is enough from now on.
                    self.flags = [flags]
                    return True
        return False

    # Tries several programs at a time. Takes pairs of a position and a program, and
    # returns the first pair whose program fails and is not the current one, or None.
    def first_failing(self, current, candidates):
        current = source(current, 0)
        candidates = iter(candidates)
        while not self.is_over():
            batch = []
            for at, lines in candidates:
                text = source(lines, 0)
                if text.count("{") == text.count("}") and text != current and text not in self.passing:
                    batch.append((at, lines, text))
                if len(batch) == self.options.jobs:
                    break
            if not batch:
                return None
            results = list(self.pool.map(lambda candidate: self.fails(candidate[1]), batch))
            for (at, lines, text), is_failing in zip(batch, results):
                if is_failing:
                    return at, lines
                self.passing.add(text)
        return None

    # Applies the first change that works, again and again. changes yields those
    # from a position on.
    def repeat(self, lines, changes, at=0):
        while found := self.first_failing(lines, changes(lines, at)):
            at, lines = found
        return lines

    # Returns the lines without some of them. Those that only one language has are
    # left if C counts, since the other would no longer mean the same.
    def cut(self, lines, start, end):
        kept = [line for line in lines[start:end] if None in line] if self.with_c else []
        return lines[:start] + kept + lines[end:]

    # Goes from the end to the start, as the uses of a variable have to go before it.
    def without_lines(self, lines):
        size = max(1, len(lines) // 2)
        while size > 0:
            step = 1 if size <= 4 else size
            lines = self.repeat(lines, lambda lines, start: (
                (at, self.cut(lines, at, at + size))
                for at in range(min(start, len(lines) - size), -1, -step)), len(lines))
            size //= 2
        return lines

    def without_a_function(self, lines, first):
        for at in range(first, len(lines)):
            if (lines[at][0] or "").startswith("fn ") and not (self.with_c and lines[at][1] is None):
                end = next(i for i in range(at, len(lines)) if lines[i][0] == "}")
                yield at, lines[:at] + lines[end + 1:]

    # Replaces an if or a loop by what is in it.
    def without_a_block(self, lines, first):
        for at in range(first, len(lines)):
            start = re.match(r"(\t+)(if|for) .*\{$", lines[at][0] or "")
            if start and not (self.with_c and lines[at][1] is None):
                end = next((i for i in range(at + 1, len(lines)) if (lines[i][0] or "").startswith(start[1] + "}")), None)
                if end is not None and lines[end][0] == start[1] + "}":
                    yield at, lines[:at] + lines[at + 1:end] + lines[end + 1:]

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
        conversion = re.search(r"\b[iuf]\d+$", text[:at])
        if conversion:
            if not re.fullmatch(r"-?[\d.]+", inner):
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

    def with_a_simple_expression(self, lines, first):
        for number in range(first, len(lines)):
            text, c = lines[number]
            for at in (i for i, char in enumerate(text or "") if char == "("):
                for start, end, instead in self.simpler(text, at):
                    yield number, lines[:number] + [(text[:start] + instead + text[end:], c)] + lines[number + 1:]

    def reduce(self, lines):
        while not self.is_over():
            before = lines
            # The calls have to go first.
            lines = self.repeat(self.without_lines(lines), self.without_a_function)
            lines = self.repeat(lines, self.without_a_block)
            if not self.with_c:
                lines = self.repeat(lines, self.with_a_simple_expression)
            if lines == before:
                break
        return lines


def reduce(options):
    lines = Generator(options.reduce).program()
    with ThreadPoolExecutor(options.jobs) as pool:
        for with_c in False, True:
            reducer = Reducer(options, pool, with_c)
            if reducer.fails(lines):
                break
        else:
            print(f"The builds of seed {options.reduce} do the same as C")
            return False
        lines = reducer.reduce(lines)
    kept = KEPT / str(options.reduce)
    kept.mkdir(parents=True, exist_ok=True)
    names = ["small.baf", "small.c"] if with_c else ["small.baf"]
    for language, name in enumerate(names):
        (kept / name).write_text(source(lines, language))
        print(source(lines, language))
    print(f"This is in {kept}", file=sys.stderr)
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
