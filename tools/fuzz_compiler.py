#!/usr/bin/env python3
"""Look for miscompiled programs by comparing Baf with a C compiler.

Each seed makes one random program, in Baf and in C with the same meaning. The
program prints what its functions return and what they leave in memory, and
the debug and optimized builds of Baf have to print the same as C. The C program
uses lambdas and templates of C++, so that each line has the same meaning as one
of Baf, but nothing of its library.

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
C_FLAGS = ["-w", "-O0", "-std=c++17", "-fno-exceptions", "-fno-rtti", "-fwrapv", "-ffp-contract=off", "-Wno-narrowing"]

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

// Maps compare the bits of floating-point keys, and those of a NaN can differ.
fn key_f32(x f32) f32 {
	if x != x {
		return 0.5
	}
	return x
}

fn key_f64(x f64) f64 {
	if x != x {
		return 0.5
	}
	return x
}
"""

# Variables are allocated one by one, as closures share them and can outlive them.
C_START = """#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef float f32;
typedef double f64;
typedef struct { const uint8_t *data; int64_t len; } str;
template <class T> static T *many(int64_t n) {
	T *to = (T *)__builtin_calloc(n, sizeof(T));
	if (!to) __builtin_abort();
	return to;
}
template <class T> static T *cell(T value) {
	T *to = many<T>(1);
	memcpy((void *)to, &value, sizeof(T));
	return to;
}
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
	uint8_t *to = many<uint8_t>(len + 1);
	memcpy(to, data, len);
	return (str){to, len};
}
static str joined(str a, str b) {
	uint8_t *to = many<uint8_t>(a.len + b.len + 1);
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
static f32 key_f32(f32 x) { return x != x ? 0.5f : x; }
static f64 key_f64(f64 x) { return x != x ? 0.5 : x; }
template <class T> static bool same_key(T a, T b) { return a == b; }
static bool same_key(f32 a, f32 b) { return !memcmp(&a, &b, 4); }
static bool same_key(f64 a, f64 b) { return !memcmp(&a, &b, 8); }
static bool same_key(str a, str b) { return compared(a, b) == 0; }
template <class K, class V> struct Map {
	K *keys; V *values; int64_t len, room;
	int64_t find(K k) { for (int64_t i = 0; i < len; i++) if (same_key(keys[i], k)) return i; return -1; }
	bool has(K k) { return find(k) >= 0; }
	V get_or(K k, V other) { int64_t i = find(k); return i < 0 ? other : values[i]; }
	V get(K k) { return get_or(k, V{}); }
	V *at(K k) {
		int64_t i = find(k);
		if (i >= 0) return values + i;
		if (len == room) {
			room = 2 * room + 8;
			keys = (K *)__builtin_realloc((void *)keys, room * sizeof(K));
			values = (V *)__builtin_realloc((void *)values, room * sizeof(V));
			if (!keys || !values) __builtin_abort();
		}
		keys[len] = k;
		values[len] = V{};
		return values + len++;
	}
	void set(K k, V v) { *at(k) = v; }
	void remove(K k) {
		int64_t i = find(k);
		if (i < 0) return;
		len--;
		memmove((void *)(keys + i), keys + i + 1, (len - i) * sizeof(K));
		memmove((void *)(values + i), values + i + 1, (len - i) * sizeof(V));
	}
};
template <class F> struct Fn;
template <class R, class... A> struct Fn<R(A...)> {
	R (*code)(void *, A...);
	void *data;
	template <class L> Fn(L l) : code([](void *l, A... a) -> R { return (*(L *)l)(a...); }), data(cell(l)) {}
	R operator()(A... a) const { return code(data, a...); }
};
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

    Types are named as in Baf: numbers, str, the structs S0, S1, ..., the enums
    E0, ..., those with payloads V0, ..., functions, such as fn(i64) str, and
    pointers to structs, such as *S0."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.lines = []  # pairs of lines; None if only one of the languages has it
        self.names = 0
        self.structs = {}  # the names, types and lengths of fields; 0 if they are no arrays
        self.enums = {}  # the variants with their numbers
        self.unions = {}  # the variants with the types of their payloads or None
        self.fn_types = {}  # the types of the parameters, the result, and a named function
        self.vars = []  # places that can be read, with their types
        self.assignable = []  # those that can be assigned to
        self.funcs = []  # names, results, slices, maps and parameters of those to call
        self.globals = []  # places with their types
        self.probes = []  # names, results and types of both parameters
        self.all_slices = []  # names and types of elements
        self.slices = []  # those that the function has
        self.all_maps = []  # names, and types of keys and values
        self.maps = []  # those that the function has
        self.keys = {}  # a few keys of each type, so that they are found again
        self.is_cheap = True  # if the current closure has no loops and calls
        self.cheap = set()  # places of closures that loops can call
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
        kind = self.r.random()
        for types, share in (self.structs, 0.17), (self.enums, 0.06), (self.unions, 0.09):
            if kind < share and types:
                return self.r.choice(list(types))
            kind -= share
        return self.scalar()

    def c_type(self, t):
        if t in self.fn_types:
            params, result, _ = self.fn_types[t]
            return f"Fn<{result}({', '.join(params)})>"
        return t

    # Returns the types that a type has in place.
    def parts(self, t):
        if t in self.structs:
            return [field for _, field, _ in self.structs[t]]
        return [payload for _, payload in self.unions.get(t, []) if payload]

    def has_floats(self, t):
        return t in FLOATS or any(self.has_floats(part) for part in self.parts(t))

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
        if t in self.enums:
            name, value = self.r.choice(self.enums[t])
            return f"{t}.{name}", self.number_pair(t, value)[1]
        if t in self.structs or t in self.unions:
            variables, self.vars = self.vars, []
            value = self.struct_literal(t, 0) if t in self.structs else self.union_literal(t, 0)
            self.vars = variables
            return value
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
            baf, c = r.choice([("1.0", "__builtin_inf()"), ("-1.0", "-__builtin_inf()"), ("0.0", '__builtin_nan("")')])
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
        numbers = [(place, other) for place, other in self.vars if other in BITS]
        if t in BITS and numbers and r.random() < 0.6:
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

    # Returns a key for a map. Many are ones that were used before.
    def key(self, t, depth):
        if t not in self.keys:
            self.keys[t] = [self.constant(t) for _ in range(6)]
        value = self.r.choice(self.keys[t]) if self.r.random() < 0.7 else self.expr(t, depth)
        if self.has_floats(t):
            return f"key_{t}({value[0]})", f"key_{t}({value[1]})"
        return value

    # Reads memory like indexed, or looks something up in a map.
    def found(self, depth, wanted):
        r = self.r
        choices = [(name, key, t, "") for name, key, t in self.maps if wanted(t)]
        for name, key, t in self.maps:
            for field_name, field, length in self.structs.get(t, []):
                if length == 0 and wanted(field):
                    choices.append((name, key, field, "." + field_name))
        if not choices or r.random() < 0.6:
            return self.indexed(depth, wanted)
        name, key, t, field = r.choice(choices)
        k = self.key(key, depth)
        if not field and r.random() < 0.3:
            other = self.expr(t, depth)
            return (f"({name}[{k[0]}] or {other[0]})", f"{name}->get_or({k[1]}, {other[1]})"), t
        return (f"{name}[{k[0]}]{field}", f"{name}->get({k[1]}){field}"), t

    # Returns an expression without side effects.
    def expr(self, t, depth):
        if depth <= 0 or self.r.random() < 0.12:
            return self.leaf(t)
        if t in self.structs or t in self.unions:
            return self.struct_expr(t, depth)
        if t in self.enums:
            found = self.found(depth - 2, lambda other: other == t)
            return found[0] if found and self.r.random() < 0.5 else self.leaf(t)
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
        if kind < 0.9 and self.enums:
            baf, c = self.expr(r.choice(list(self.enums)), depth - 1)
            return f"{t}({baf})", f"(({t}){c})"
        if kind < 0.92 and self.maps:
            name = r.choice(self.maps)[0]
            return f"{t}(len({name}))", f"(({t}){name}->len)"
        found = self.found(depth - 2, lambda other: other in BITS)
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
            c_name = "__builtin_" + {"abs": "fabs"}.get(name, name) + ("f" if t == "f32" else "")
            return f"math.{name}({baf})", f"{c_name}({c})"
        if kind < 0.85:
            source = r.choice(INTS + FLOATS)
            return self.converted(t, self.expr(source, depth - 1), source)
        found = self.found(depth - 2, lambda other: other in BITS)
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
        named = list(self.enums) + list(self.unions)
        if kind < 0.87 and named:
            t = r.choice(named)
            baf, c = self.expr(t, depth - 1)
            return f"({baf}).name()", f"name_{t}({c})"
        found = self.found(depth - 2, lambda other: other == "str")
        return found[0] if found else self.leaf("str")

    def struct_expr(self, t, depth):
        if self.r.random() < 0.5:
            return self.struct_literal(t, depth - 1) if t in self.structs else self.union_literal(t, depth - 1)
        found = self.found(depth - 2, lambda other: other == t)
        return found[0] if found else self.leaf(t)

    def union_literal(self, t, depth):
        tag = self.r.randrange(len(self.unions[t]))
        name, payload = self.unions[t][tag]
        if payload is None:
            return f"{t}.{name}", f"(({t}){{.tag = {tag}}})"
        baf, c = self.stored(payload, self.expr(payload, min(depth, 2)))
        return f"{t}.{name}({baf})", f"(({t}){{.tag = {tag}, .{name} = {c}}})"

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
        return f"{t}{{{', '.join(baf)}}}", f"(({t}){{{', '.join(c)}}})"

    def stored(self, t, value):
        is_short = re.fullmatch('"[^"]*"', value[0])
        return (f"cut({value[0]})", f"cut({value[1]})") if t == "str" and not is_short else value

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
        op = r.choice(["==", "!="] if t not in BITS and t != "str" else ["<", "<=", ">", ">=", "==", "!="])
        a, b = self.expr(t, depth - 1), self.operand(t, depth - 1) if t in BITS else self.expr(t, depth - 1)
        if t == "str" and r.random() < 0.6:
            a, b = self.leaf(t), self.constant(t)
        if t in self.structs or t in self.unions:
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
        readable, assignable, maps = len(self.vars), len(self.assignable), len(self.maps)
        for _ in range(statements):
            kind = r.random()
            if kind < 0.2 or not self.assignable:
                self.declare(indent, self.any_type())
            elif kind < 0.36:
                self.assign(indent, *r.choice(self.assignable), 4)
            elif kind < 0.45:
                self.test(indent)
            elif kind < 0.54:
                found = self.indexed(1, lambda other: True)
                if found:
                    self.assign(indent, *found, 3)
            elif kind < 0.62:
                self.change_map(indent, depth, in_loop)
            elif kind < 0.68:
                self.call_closure(indent, in_loop)
            elif kind < 0.72 and depth > 0:
                self.new_closure(indent, r.choice(list(self.fn_types)), depth - 1)
            elif kind < 0.8 and depth > 0:
                self.branch(indent, depth, in_loop)
            elif kind < 0.84 and depth > 0:
                self.switch(indent, depth, in_loop)
            elif kind < 0.9 and depth > 0:
                self.loop(indent, depth)
            elif kind < 0.91 and depth > 0:
                self.loop_over_string(indent)
            elif kind < 0.93 and in_loop:
                baf, c = self.condition(2)
                leave = r.choice(["break", "continue"])
                self.emit(indent, f"if {baf} {{", f"if ({c}) {{")
                self.emit(indent + 1, leave, leave + ";")
                self.emit(indent, "}", "}")
            elif kind < 0.95 and depth > 0 and not in_loop:
                self.closures_of_loop(indent, depth)
            elif depth > 0 and not in_loop:
                self.call(indent)
        del self.vars[readable:]
        del self.assignable[assignable:]
        del self.maps[maps:]

    def declare(self, indent, t):
        baf, c = self.stored(t, self.expr(t, 3))
        name = self.fresh()
        self.emit(indent, f"var {name} {t} = {baf}", f"{t} *{name} = cell<{t}>({c});")
        self.emit(indent, f"_ = {name}", ";")
        self.add_place((name, f"(*{name})"), t)
        return name

    def branch(self, indent, depth, in_loop):
        r = self.r
        baf, c = self.condition(3)
        self.emit(indent, f"if {baf} {{", f"if ({c}) {{")
        self.block(indent + 1, depth - 1, in_loop, r.randint(1, 3))
        if r.random() < 0.5:
            self.emit(indent, "} else {", "} else {")
            self.block(indent + 1, depth - 1, in_loop, r.randint(1, 3))
        self.emit(indent, "}", "}")

    # Begins a loop. Each round has a variable of its own.
    def count_to(self, indent, times):
        self.is_cheap = False
        i = self.fresh()
        self.emit(indent, f"for {i} := range i64({times}) {{",
                  f"for (i64 {i}_ = 0; {i}_ < {times}; {i}_++) {{ i64 *{i} = cell({i}_);")
        self.emit(indent + 1, f"_ = {i}", ";")
        self.vars.append(((i, f"(*{i})"), "i64"))
        return i

    def loop(self, indent, depth):
        r = self.r
        times = r.choice([1, 2, 3, 4, 7, 8, ELEMENTS, ELEMENTS, ELEMENTS, 33])
        i = self.count_to(indent, times)
        numbers = [s for s in self.slices if s[1] in BITS]
        if times == ELEMENTS and numbers and r.random() < 0.6:
            # Combines whole slices, which the optimizer may do with vectors.
            (to, t), (source, other) = r.choice(numbers), r.choice(numbers)
            op = r.choice(["+", "-", "*", "/"] if t in FLOATS else ["+", "-", "^", "&", "|"])
            a, b = self.converted(t, (f"{source}[{i}]", f"{source}[*{i}]"), other), self.expr(t, 2)
            c = f"({t})({a[1]} {op} {b[1]})" if t in INTS else self.float_operation(t, op, a[1], b[1])
            self.emit(indent + 1, f"{to}[{i}] = {a[0]} {op} {b[0]}", f"{to}[*{i}] = {c};")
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
        self.is_cheap = False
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

    # Can emit lines first that make closures.
    def arguments(self, indent, slices, maps, params, value):
        args = [(name, name) for name, *_ in slices + maps]
        for t in params:
            if t in self.fn_types:
                args.append(self.closure(indent, t))
            else:
                args.append(self.address(t[1:]) if t[0] == "*" else self.stored(t, value(t)))
        return None if None in args else [", ".join(side) for side in zip(*args)] or ["", ""]

    def call(self, indent):
        r = self.r
        funcs = [f for f in self.callable() if f[1] not in self.fn_types]
        if not funcs:
            return
        name, result, slices, maps, params = r.choice(funcs)
        self.is_cheap = False
        self.keep(indent, (name, name), result,
                  self.arguments(indent, slices, maps, params, lambda t: self.expr(t, 2)))

    # Returns the functions whose slices and maps are there.
    def callable(self):
        return [f for f in self.funcs if all(s in self.slices for s in f[2]) and all(m in self.maps for m in f[3])]

    # Assigns the result of a call to a place that fits.
    def keep(self, indent, func, result, args):
        places = [(place, t) for place, t in self.assignable if t == result or t in BITS and result in BITS]
        if args is None or not places:
            return
        place, t = self.r.choice(places)
        baf, c = f"{func[0]}({args[0]})", f"{func[1]}({args[1]})"
        if t != result:
            baf, c = self.converted(t, (baf, c), result)
        self.emit(indent, f"{place[0]} = {baf}", f"{place[1]} = {c};")

    # Returns a closure or named function without side effects of its own.
    def closure(self, indent, t):
        r = self.r
        same = [place for place, other in self.vars if other == t]
        kind = r.random()
        if same and kind < 0.4:
            return r.choice(same)
        if kind < 0.55:
            name = self.fn_types[t][2]
            return name, f"{self.c_type(t)}({name})"
        if kind < 0.75:
            return self.new_closure(indent, t, 1)
        # One that is only an expression.
        params, result, _ = self.fn_types[t]
        baf, c, cells, count = self.closure_params(params)
        value = self.stored(result, self.expr(result, 2))
        del self.vars[count:]
        return (f"({baf}) {result} => {value[0]}",
                f"{self.c_type(t)}([=]({c}) -> {result} {{ {cells} return {value[1]}; }})")

    # Makes the parameters of a closure known. Returns them in both languages, what
    # C begins with, and how many variables there were before.
    def closure_params(self, params):
        count = len(self.vars)
        names = [(self.fresh(), t) for t in params]
        for name, t in names:
            self.vars.append(((name, f"(*{name})"), t))
        return (", ".join(f"{name} {t}" for name, t in names), ", ".join(f"{t} {name}_" for name, t in names),
                " ".join(f"{t} *{name} = cell({name}_);" for name, t in names), count)

    # Writes a closure that can change what it captures, after some text and
    # before another.
    def write_closure(self, indent, t, depth, before, after=("", ";")):
        r = self.r
        params, result, _ = self.fn_types[t]
        baf, c, cells, count = self.closure_params(params)
        assignable, was_cheap = len(self.assignable), self.is_cheap
        self.assignable += self.vars[count:]
        self.is_cheap = True
        self.emit(indent, f"{before[0]}({baf}) {result} => {{",
                  f"{before[1]}{self.c_type(t)}([=]({c}) -> {result} {{ {cells}")
        self.block(indent + 1, depth, False, r.randint(1, 4))
        baf, c = self.stored(result, self.expr(result, 2))
        self.emit(indent + 1, f"return {baf}", f"return {c};")
        self.emit(indent, "}" + after[0], "})" + after[1])
        is_cheap, self.is_cheap = self.is_cheap, was_cheap
        del self.vars[count:]
        del self.assignable[assignable:]
        return is_cheap

    # Declares a variable with a closure and returns it.
    def new_closure(self, indent, t, depth):
        r = self.r
        makers = [f for f in self.callable() if f[1] == t]
        if makers and r.random() < 0.4:
            func, _, slices, maps, params = r.choice(makers)
            args = self.arguments(indent, slices, maps, params, lambda t: self.expr(t, 2))
            if args is not None:
                self.is_cheap = False
                name = self.fresh()
                self.emit(indent, f"{name} := {func}({args[0]})", f"{self.c_type(t)} *{name} = cell({func}({args[1]}));")
                self.emit(indent, f"_ = {name}", ";")
                self.vars.append(((name, f"(*{name})"), t))
                return self.vars[-1][0]
        name = self.fresh()
        place = name, f"(*{name})"
        if self.write_closure(indent, t, depth, (f"{name} := ", f"{self.c_type(t)} *{name} = cell("), ("", ");")):
            self.cheap.add(name)
        self.emit(indent, f"_ = {name}", ";")
        self.vars.append((place, t))
        return place

    def call_closure(self, indent, in_loop):
        r = self.r
        closures = [(place, t) for place, t in self.vars
                    if t in self.fn_types and (place[0] in self.cheap or not in_loop)]
        if not closures:
            return
        place, t = r.choice(closures)
        if place[0] not in self.cheap:
            self.is_cheap = False
        params, result, _ = self.fn_types[t]
        for _ in range(r.choice([1, 1, 2])):
            self.keep(indent, place, result, self.arguments(indent, [], [], params, lambda t: self.expr(t, 2)))

    # Makes a closure in each round of a loop, which has the variables of its round.
    def closures_of_loop(self, indent, depth):
        r = self.r
        t, times = r.choice(list(self.fn_types)), r.choice([2, 3, 4])
        funcs, c_type = self.fresh(), self.c_type(t)
        self.emit(indent, f"{funcs} := make([]{t}, {times})", f"{c_type} *{funcs} = many<{c_type}>({times});")
        i = self.count_to(indent, times)
        assignable = len(self.assignable)
        self.add_place(*self.vars.pop())
        self.declare(indent + 1, self.any_type())
        self.write_closure(indent + 1, t, depth - 1, (f"{funcs}[{i}] = ", f"{funcs}[{i}_] = "))
        self.emit(indent, "}", "}")
        while self.vars[-1][0][0] != i:
            self.vars.pop()
        self.vars.pop()
        del self.assignable[assignable:]
        i = self.count_to(indent, times)
        params, result, _ = self.fn_types[t]
        for _ in range(2):
            self.keep(indent + 1, (f"{funcs}[{i}]", f"{funcs}[*{i}]"), result,
                      self.arguments(indent + 1, [], [], params, lambda t: self.expr(t, 1)))
        self.vars.pop()
        self.emit(indent, "}", "}")

    # Tells the variants of an enum apart, or a few numbers.
    def switch(self, indent, depth, in_loop):
        r = self.r
        kind = r.random()
        t = r.choice(INTS if kind < 0.25 else list(self.enums) if kind < 0.55 else list(self.unions))
        baf, c = self.expr(t, 2)
        if t in INTS:
            numbers = {self.number(t) for _ in range(r.randint(2, 7))}
            cases = [(self.number_pair(t, number), None) for number in sorted(numbers)]
        elif t in self.enums:
            cases = [((f".{name}", self.number_pair(t, number)[1]), None) for name, number in self.enums[t]]
        else:
            cases = [((f".{name}", str(tag)), payload) for tag, (name, payload) in enumerate(self.unions[t])]
        r.shuffle(cases)
        has_default = t in INTS or r.random() < 0.3
        if has_default and t not in INTS:
            cases.pop()
        value = self.fresh()
        self.emit(indent, f"switch {baf} {{",
                  f"switch ({t} {value} = {c}; {value}{'.tag' if t in self.unions else ''}) {{ {{")
        while cases:
            (name, number), payload = cases.pop()
            readable, assignable = len(self.vars), len(self.assignable)
            if payload and r.random() < 0.8:
                n = self.fresh()
                self.emit(indent, f"case {name}({n}):",
                          f"}} break; case {number}: {{ {payload} *{n} = cell({value}{name});")
                self.emit(indent + 1, f"_ = {n}", ";")
                self.add_place((n, f"(*{n})"), payload)
            else:
                group = [(name, number)]
                while cases and r.random() < 0.3:
                    group.append(cases.pop()[0])
                self.emit(indent, f"case {', '.join(g[0] for g in group)}:",
                          f"}} break; {' '.join(f'case {g[1]}:' for g in group)} {{")
            self.block(indent + 1, depth - 1, in_loop, r.randint(1, 2))
            del self.vars[readable:]
            del self.assignable[assignable:]
        if has_default:
            self.emit(indent, "default:", "} break; default: {")
            self.block(indent + 1, depth - 1, in_loop, 1)
        self.emit(indent, "}", "} }")

    # Changes a map, or looks at whether it has a key.
    def change_map(self, indent, depth, in_loop):
        r = self.r
        kind = r.random()
        if self.enums and kind < 0.1:
            # A number that may be none of the variants.
            t = r.choice(list(self.enums))
            source = r.choice(INTS)
            baf, c = self.expr(source, 2)
            if r.random() < 0.5:
                baf, c = f"({baf} & 7)", f"(({source})({c} & 7))"
            name, ok = self.fresh(), self.fresh()
            self.emit(indent, f"{name}, {ok} := enum_from<{t}>({baf})",
                      f"{t} *{name} = cell(from_{t}({c})); bool {ok} = is_{t}({c});")
            self.emit(indent, f"_ = {name}", ";")
            self.add_place((name, f"(*{name})"), t)
            self.if_found(indent, ok, depth, in_loop)
            return
        if not self.maps:
            return
        m, key, t = r.choice(self.maps)
        k = self.key(key, 2)
        if kind < 0.35:
            baf, c = self.stored(t, self.expr(t, 3))
            self.emit(indent, f"{m}[{k[0]}] = {baf}", f"{m}->set({k[1]}, {c});")
        elif kind < 0.55 and t in BITS:
            op = r.choice(["+", "-", "*", "/"] if t in FLOATS else ["+", "-", "*", "&", "|", "^"])
            baf, c = self.expr(t, 2)
            result = self.float_operation(t, op, "*to", "by") if t in FLOATS else f"({t})(*to {op} by)"
            self.emit(indent, f"{m}[{k[0]}] {op}= {baf}",
                      f"{{ {t} by = {c}, *to = {m}->at({k[1]}); *to = {result}; }}")
        elif kind < 0.7:
            self.emit(indent, f"delete({m}, {k[0]})", f"{m}->remove({k[1]});")
        elif kind < 0.82:
            name, ok = self.fresh(), self.fresh()
            self.emit(indent, f"{name}, {ok} := {m}[{k[0]}]",
                      f"{t} *{name} = cell({m}->get({k[1]})); bool {ok} = {m}->has({k[1]});")
            self.emit(indent, f"_ = {name}", ";")
            self.add_place((name, f"(*{name})"), t)
            self.if_found(indent, ok, depth, in_loop)
        elif kind < 0.86:
            self.emit(indent, r.choice([f"shrink({m})", f"grow({m}, {r.choice([1, 9, 40])})"]), ";")
        elif kind < 0.9:
            name = self.fresh()
            baf, c = self.stored(t, self.expr(t, 2))
            is_nil = r.random() < 0.2
            self.emit(indent, f"var {name} map[{key}]{t} = nil" if is_nil else f"{name} := map[{key}]{t}{{{k[0]}: {baf}}}",
                      f"Map<{key}, {t}> *{name} = cell(Map<{key}, {t}>{{}});" +
                      ("" if is_nil else f" {name}->set({k[1]}, {c});"))
            self.emit(indent, f"_ = {name}", ";")
            if is_nil:
                # Reads find nothing in it, and writes are not allowed.
                self.emit(indent, f"delete({name}, {k[0]})", ";")
                places = [place for place, other in self.assignable if other == t]
                if places:
                    place = r.choice(places)
                    self.emit(indent, f"{place[0]} = {name}[{k[0]}]", f"{place[1]} = {name}->get({k[1]});")
            else:
                self.maps.append((name, key, t))
        elif not in_loop:
            self.range_over_map(indent, m, key, t)

    def if_found(self, indent, ok, depth, in_loop):
        self.emit(indent, f"if {ok} {{", f"if ({ok}) {{")
        self.block(indent + 1, min(depth, 1) - 1, in_loop, 1)
        self.emit(indent, "}", "}")

    # Adds up something of each entry, as their order is not defined.
    def range_over_map(self, indent, m, key, t, can_change=True):
        r = self.r
        self.is_cheap = False
        total, k, v = self.fresh(), self.fresh(), self.fresh()
        self.emit(indent, f"var {total} u64 = 0", f"u64 *{total} = cell<u64>(0);")
        self.emit(indent, f"for {k}, {v} := range {m} {{",
                  f"for (i64 {k}_ = {m}->len - 1; {k}_ >= 0; {k}_--) {{ "
                  f"{key} *{k} = cell({m}->keys[{k}_]); {t} *{v} = cell({m}->values[{k}_]);")
        a, b = self.bits((k, f"(*{k})"), key), self.bits((v, f"(*{v})"), t)
        self.emit(indent + 1, f"{total} += (({a[0]} * 6364136223846793005) ^ {b[0]}) * 1099511628211",
                  f"*{total} += (({a[1]} * 6364136223846793005ULL) ^ {b[1]}) * 1099511628211ULL;")
        kind = r.random()
        if can_change and kind < 0.6:
            # What the entries become must not depend on their order.
            maps, self.maps = self.maps, []
            count = len(self.vars)
            self.vars += [((k, f"(*{k})"), key), ((v, f"(*{v})"), t)]
            if kind < 0.35:
                baf, c = self.condition(2)
                self.emit(indent + 1, f"if {baf} {{", f"if ({c}) {{")
                self.emit(indent + 2, f"delete({m}, {k})", f"{m}->remove(*{k});")
                self.emit(indent + 1, "}", "}")
            else:
                baf, c = self.stored(t, self.expr(t, 2))
                self.emit(indent + 1, f"{m}[{k}] = {baf}", f"{m}->set(*{k}, {c});")
            del self.vars[count:]
            self.maps = maps
        self.emit(indent, "}", "}")
        self.add_place((total, f"(*{total})"), "u64")
        return total

    def function(self, name):
        r = self.r
        params = []
        for _ in range(r.randint(1, 5)):
            kind = r.random()
            params.append("*" + r.choice(list(self.structs)) if kind < 0.15 else
                          r.choice(list(self.fn_types)) if kind < 0.25 else self.any_type())
        result = r.choice(list(self.fn_types)) if r.random() < 0.2 else self.any_type()
        self.slices = [s for s in self.all_slices if r.random() < 0.6]
        maps = [m for m in self.all_maps if r.random() < 0.5]
        self.maps = list(maps)
        self.vars, self.assignable = [], []
        if r.random() < 0.6:
            self.only_baf("@hint.no_inline()")
        baf = [f"{s} []{t}" for s, t in self.slices] + [f"{m} map[{k}]{v}" for m, k, v in maps]
        baf += [f"p{i} {t}" for i, t in enumerate(params)]
        c = [f"{t} *{s}" for s, t in self.slices] + [f"Map<{k}, {v}> *{m}" for m, k, v in maps]
        cells = []
        for i, t in enumerate(params):
            is_pointer = t[0] == "*"
            c.append(f"{t[1:]} *p{i}" if is_pointer else f"{self.c_type(t)} p{i}_")
            if not is_pointer:
                cells.append(f" {self.c_type(t)} *p{i} = cell(p{i}_);")
            self.add_place((f"p{i}", f"(*p{i})"), t.lstrip("*"), t not in self.fn_types)
            if is_pointer:
                # Baf reads fields through a pointer like those of a struct.
                for places in self.vars, self.assignable:
                    places[:] = [((f"(*p{i})" if p[0] == f"p{i}" else p[0], p[1]), u) for p, u in places]
        self.emit(0, f"fn {name}({', '.join(baf)}) {result} {{", f"static {self.c_type(result)} {name}({', '.join(c)}) {{{''.join(cells)}")
        t = r.choice(INTS)
        self.emit(1, f"var acc {t} = 1", f"{t} *acc = cell<{t}>(1);")
        self.add_place(("acc", "(*acc)"), t)
        for place, t in self.globals:
            if r.random() < 0.5:
                self.add_place(place, t)
        self.block(1, 3, False, r.randint(4, 9))
        if result in self.fn_types:
            self.write_closure(1, result, 2, ("return ", "return "))
            self.emit(0, "}", "}")
            self.funcs.append((name, result, self.slices, maps, params))
            return
        baf, c = self.expr(result, 3)
        if result in INTS:
            baf, c = f"{baf} ^ {result}(acc)", f"({result})({c} ^ ({result})*acc)"
        else:
            baf, c = self.stored(result, (baf, c))
        self.emit(1, f"return {baf}", f"return {c};")
        self.emit(0, "}", "}")
        self.funcs.append((name, result, self.slices, maps, params))

    # Makes a function of a few operations. main calls it with special values and
    # prints each result, so that nothing hides a wrong one.
    def probe(self, name):
        r = self.r
        t = self.any_type() if r.random() < 0.3 else self.scalar()
        self.vars = [(("p0", "p0"), t), (("p1", "p1"), t)]
        self.assignable, self.slices, self.maps = [], [], []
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
    def bits(self, value, t):
        if t in INTS or t in self.enums:
            return f"u64({value[0]})", f"((u64){value[1]})"
        return f"bits_{t}({value[0]})", f"bits_{t}({value[1]})"

    def print(self, indent, value, t):
        if t in INTS:
            c = '"%llu\\n", (unsigned long long)' if t[0] == "u" else '"%lld\\n", (long long)'
            self.emit(indent, f'fmt.printf("%d\\n", {value[0]})', f"printf({c}{value[1]});")
        else:
            baf, c = self.bits(value, t)
            self.emit(indent, f'fmt.printf("%d\\n", {baf})', f'printf("%llu\\n", (unsigned long long){c});')

    def struct_type(self, name):
        r = self.r
        fields = []
        for i in range(r.choice([1, 2, 2, 3, 3, 4, 6])):
            t = self.any_type()
            fields.append((f"{'abcdef'[i]}", t, r.choice([2, 4]) if t in BITS and r.random() < 0.15 else 0))
        self.structs[name] = fields
        self.emit(0, f"type {name} struct {{", f"struct {name} {{")
        for n, t, length in fields:
            size = f"[{length}]" if length else ""
            self.emit(1, f"{n} {size}{t}", f"{t} {n}{size};")
        self.emit(0, "}", "};")
        self.only_baf("")
        self.emit(0, f"fn bits_{name}(v {name}) u64 {{", f"static u64 bits_{name}({name} v) {{")
        self.emit(1, "h := u64(7)", "u64 h = 7;")
        equal, same, keys = [], [], []
        for n, t, length in fields:
            for at in [f"[{i}]" for i in range(length)] or [""]:
                place = f"{n}{at}"
                baf, c = self.bits((f"v.{place}",) * 2, t)
                self.emit(1, f"h = (h ^ {baf}) * 1099511628211", f"h = (h ^ {c}) * 1099511628211ULL;")
                equal.append(self.equal(t, f"a.{place}", f"b.{place}"))
                same.append(f"same_key(a.{place}, b.{place})")
                if self.has_floats(t):
                    keys.append(f"v.{place} = key_{t}(v.{place})")
        self.emit(1, "return h", "return h;")
        self.emit(0, "}", "}")
        self.only_c(f"static bool EQ_{name}({name} a, {name} b) {{ return {' && '.join(equal)}; }}",
                    f"static bool same_key({name} a, {name} b) {{ return {' && '.join(same)}; }}")
        if keys:
            self.only_baf("", f"fn key_{name}(v {name}) {name} {{", *("\t" + k for k in keys), "\treturn v", "}")
            self.only_c(f"static {name} key_{name}({name} v) {{ {'; '.join(keys)}; return v; }}")
        self.only_baf("")

    # Returns a comparison in C.
    def equal(self, t, a, b):
        if t in self.structs or t in self.unions:
            return f"EQ_{t}({a}, {b})"
        return f"compared({a}, {b}) == 0" if t == "str" else f"{a} == {b}"

    def enum_type(self, name):
        r = self.r
        backing = r.choice(INTS)
        numbers = {0}
        for _ in range(r.randint(1, 8)):
            numbers.add(r.randint(0, 9) if r.random() < 0.6 else self.number(backing))
        numbers = r.sample(sorted(numbers), len(numbers))
        self.enums[name] = [("abcdefghi"[i], number) for i, number in enumerate(numbers)]
        self.only_baf(f"type {name} enum {backing} {{", *(f"\t{n} = {number}" for n, number in self.enums[name]), "}", "")
        numbers = [(n, self.number_pair(backing, number)[1]) for n, number in self.enums[name]]
        self.only_c(
            f"typedef {backing} {name};",
            f"static bool is_{name}(__int128 x) {{ return {' || '.join(f'x == {c}' for _, c in numbers)}; }}",
            f"static {name} from_{name}(__int128 x) {{ return is_{name}(x) ? ({name})x : 0; }}",
            f"static str name_{name}({name} x) {{",
            *(f'\tif (x == {c}) return (str){{(const uint8_t *)"{n}", 1}};' for n, c in numbers),
            "\t__builtin_abort();", "}",
        )

    # Makes an enum with payloads. C has a place for each of them.
    def union_type(self, name):
        r = self.r
        variants = [("abcde"[i], self.any_type() if r.random() < 0.75 else None) for i in range(r.randint(2, 5))]
        if not any(payload for _, payload in variants):
            variants[-1] = variants[-1][0], self.any_type()
        self.unions[name] = variants
        payloads = [(i, n, t) for i, (n, t) in enumerate(variants) if t]
        self.only_baf(f"type {name} enum {{", *(f"\t{n}({t})" if t else f"\t{n}" for n, t in variants), "}", "")
        self.only_baf(f"fn bits_{name}(v {name}) u64 {{", "\tswitch v {")
        for i, (n, t) in enumerate(variants):
            if t:
                self.only_baf(f"\tcase .{n}(p):", f"\t\treturn {i} + ({self.bits(('p', 'p'), t)[0]} * 1099511628211)")
            else:
                self.only_baf(f"\tcase .{n}:", f"\t\treturn {i}")
        self.only_baf("\t}", "}", "")
        self.only_c(
            f"struct {name} {{ int tag; {' '.join(f'{t} {n};' for _, n, t in payloads)} }};",
            f"static u64 bits_{name}({name} v) {{",
            *(f"\tif (v.tag == {i}) return {i} + ({self.bits((n, f'v.{n}'), t)[1]} * 1099511628211ULL);" for i, n, t in payloads),
            "\treturn v.tag;", "}",
            f"static bool EQ_{name}({name} a, {name} b) {{",
            *(f"\tif (a.tag == {i} && b.tag == {i}) return {self.equal(t, f'a.{n}', f'b.{n}')};" for i, n, t in payloads),
            "\treturn a.tag == b.tag;", "}",
            f"static bool same_key({name} a, {name} b) {{",
            *(f"\tif (a.tag == {i} && b.tag == {i}) return same_key(a.{n}, b.{n});" for i, n, t in payloads),
            "\treturn a.tag == b.tag;", "}",
            f'static str name_{name}({name} v) {{ return (str){{(const uint8_t *)"abcde" + v.tag, 1}}; }}',
        )
        floats = [(n, t) for _, n, t in payloads if self.has_floats(t)]
        if floats:
            self.only_baf(f"fn key_{name}(v {name}) {name} {{", "\tswitch v {")
            for n, t in floats:
                self.only_baf(f"\tcase .{n}(p):", f"\t\treturn {name}.{n}(key_{t}(p))")
            if len(floats) < len(variants):
                self.only_baf("\tdefault:", "\t\treturn v")
            self.only_baf("\t}", "}", "")
            self.only_c(f"static {name} key_{name}({name} v) {{ "
                        f"{' '.join(f'v.{n} = key_{t}(v.{n});' for n, t in floats)} return v; }}")

    # Makes a variable of the package. Its first value is built into the program.
    def global_variable(self, name):
        t = self.any_type()
        baf, c = self.constant(t)
        while " / " in baf:  # an infinity or NaN
            baf, c = self.constant(t)
        self.emit(0, f"var {name} {t} = {baf}", f"static {t} *{name} = cell<{t}>({c});")
        self.globals.append(((name, f"(*{name})"), t))

    # Makes a type of functions, and a named function that has it.
    def fn_type(self):
        params, result = [self.any_type() for _ in range(self.r.choice([0, 1, 1, 2, 2, 3]))], self.any_type()
        t = f"fn({', '.join(params)}) {result}"
        if t in self.fn_types:
            return
        name = f"named{len(self.fn_types)}"
        self.fn_types[t] = params, result, name
        self.vars = [((f"p{i}", f"p{i}"), param) for i, param in enumerate(params)]
        baf, c = self.stored(result, self.expr(result, 2))
        self.emit(0, f"fn {name}({', '.join(f'p{i} {param}' for i, param in enumerate(params))}) {result} {{",
                  f"static {result} {name}({', '.join(f'{param} p{i}' for i, param in enumerate(params))}) {{")
        self.emit(1, f"return {baf}", f"return {c};")
        self.emit(0, "}", "}")

    # Makes a map large enough to grow step by step, and removes much of it again.
    def large_map(self):
        r = self.r
        key, t = r.choice(["i32", "u32", "i64", "u64"]), self.any_type()
        # Often stops just after it began to move the entries.
        times = r.choice([1433, 1433, 2867, 2867, r.randint(100, 2800)]) + r.randint(0, 40)
        factor, seed = r.choice([1, 7, 64, 4096]), self.number_pair("u64", r.getrandbits(64))
        self.emit(1, f"large := make(map[{key}]{t})", f"Map<{key}, {t}> *large = cell(Map<{key}, {t}>{{}});")
        i = self.count_to(1, times)
        k = self.converted(key, (f"({i} * {factor})", f"(*{i} * {factor})"), "i64")
        self.vars.append((k, key))
        baf, c = self.stored(t, self.expr(t, 2))
        self.emit(2, f"large[{k[0]}] = {baf}", f"large->set({k[1]}, {c});")
        some = r.choice([0, 0, 1])
        self.emit(2, f"if (u64({i}) * {seed[0]}) >> 62 < {some} {{", f"if (((u64)*{i} * {seed[1]}) >> 62 < {some}) {{")
        k = self.converted(key, (f"({i} / 2 * {factor})", f"(*{i} / 2 * {factor})"), "i64")
        self.emit(3, f"delete(large, {k[0]})", f"large->remove({k[1]});")
        self.emit(2, "}", "}")
        self.emit(1, "}", "}")
        del self.vars[-2:]
        self.emit(1, "found := 0", "i64 found = 0;")
        i = self.count_to(1, times)
        k = self.converted(key, (f"({i} * {factor})", f"(*{i} * {factor})"), "i64")
        self.emit(2, f"if _, ok := large[{k[0]}]; ok {{", f"if (large->has({k[1]})) {{")
        self.emit(3, "found++", "found++;")
        self.emit(2, "}", "}")
        self.emit(1, "}", "}")
        self.vars.pop()
        self.print(1, ("found", "found"), "i64")
        for _ in range(2):
            total = self.range_over_map(1, "large", key, t)
            self.print(1, (total, f"*{total}"), "u64")
            self.print(1, ("len(large)", "large->len"), "i64")

    def main(self):
        r = self.r
        self.slices, self.maps = self.all_slices, []
        self.emit(0, "fn main() void {", "int main(void) {")
        for name, t in self.slices:
            self.emit(1, f"{name} := make([]{t}, {ELEMENTS})", f"static {t} {name}[{ELEMENTS}];")
        # The optimizer does not find out what x is.
        self.emit(1, "var x u64 = 88172645463325252", "static u64 x = 88172645463325252ULL;")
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
                baf, c = self.struct_literal(t, 2) if t in self.structs else self.union_literal(t, 2)
            self.emit(2, f"{name}[i] = {baf}", f"{name}[i] = {c};")
            if t in FLOATS:
                for _ in range(3):
                    baf, c = self.float_constant(t)
                    self.emit(2, f"{name}[i64(x >> 60)] = {baf}", f"{name}[x >> 60] = {c};")
                    self.emit(2, "x = x * 6364136223846793005", "x = x * 6364136223846793005ULL;")
        self.emit(1, "}", "}")

        def value(t):
            if r.random() < 0.5 and t in BITS or t == "str":
                return self.constant(t)
            if t in INTS:
                return f"{t}(x)", f"({t})x"
            return self.expr(t, 2)

        for name, key, t in self.all_maps:
            self.emit(1, f"{name} := make(map[{key}]{t})", f"Map<{key}, {t}> *{name} = cell(Map<{key}, {t}>{{}});")
            for _ in range(r.choice([0, 3, 8, 12])):
                k, (baf, c) = self.key(key, 2), self.stored(t, value(t))
                self.emit(1, f"{name}[{k[0]}] = {baf}", f"{name}->set({k[1]}, {c});")
        self.maps = list(self.all_maps)
        for name, result, slices, maps, params in self.funcs:
            for _ in range(5):
                args = self.arguments(1, slices, maps, params, value)
                if args is None:
                    continue
                to = self.fresh()
                place = to, f"(*{to})"
                self.emit(1, f"{to} := {name}({args[0]})",
                          f"{self.c_type(result)} *{to} = cell({name}({args[1]}));")
                if result in self.fn_types:
                    self.vars.append((place, result))
                    for _ in range(2):
                        self.call_and_print(place, result, value)
                    continue
                self.print(1, place, result)
                baf, c = self.bits(place, result)
                self.emit(1, f"x = (x * 6364136223846793005) + {baf}", f"x = (x * 6364136223846793005ULL) + {c};")
                if result not in BITS and r.random() < 0.5:
                    self.add_place(place, result)
        for place, t in [(place, t) for place, t in self.vars if t in self.fn_types]:
            self.call_and_print(place, t, value)
        for name, result, t in self.probes:
            for _ in range(8):
                a, b = self.constant(t), self.constant(t)
                to = self.fresh()
                self.emit(1, f"{to} := {name}({a[0]}, {b[0]})", f"{result} {to} = {name}({a[1]}, {b[1]});")
                self.print(1, (to, to), result)
        for name, t in self.slices:
            self.emit(1, f"for i := range i64({ELEMENTS}) {{", f"for (i64 i = 0; i < {ELEMENTS}; i++) {{")
            self.print(2, (f"{name}[i]",) * 2, t)
            self.emit(1, "}", "}")
        for place, t in self.globals:
            self.print(1, place, t)
        for name, key, t in self.all_maps:
            total = self.range_over_map(1, name, key, t, False)
            self.print(1, (total, f"*{total}"), "u64")
            self.print(1, (f"len({name})", f"{name}->len"), "i64")
        if r.random() < 0.3:
            self.large_map()
        self.only_c("\treturn 0;")
        self.emit(0, "}", "}")

    def call_and_print(self, func, t, value):
        params, result, _ = self.fn_types[t]
        args = self.arguments(1, [], [], params, value)
        to = self.fresh()
        self.emit(1, f"{to} := {func[0]}({args[0]})", f"{result} {to} = {func[1]}({args[1]});")
        self.print(1, (to, to), result)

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
        kinds = [self.struct_type, self.enum_type, self.union_type]
        kinds += r.choices(kinds, weights=[3, 1, 2], k=r.randint(0, 4))
        r.shuffle(kinds)
        for kind in kinds:
            types, letter = {self.struct_type: (self.structs, "S"), self.enum_type: (self.enums, "E")}.get(
                kind, (self.unions, "V"))
            kind(f"{letter}{len(types)}")
        self.all_slices = [
            ("s8", "u8"), ("s16", "i16"), ("s32", r.choice(["i32", "u32"])), ("s64", r.choice(["i64", "u64"])),
            ("sf32", "f32"), ("sf64", "f64"), ("ss", r.choice(list(self.structs))),
            ("sv", r.choice(list(self.unions))),
        ]
        for i in range(3):
            self.fn_type()
        for i in range(r.randint(2, 4)):
            key = self.any_type() if r.random() < 0.5 else r.choice([*INTS, "str", "str"])
            self.all_maps.append((f"m{i}", key, self.any_type()))
        for i in range(3):
            self.global_variable(f"g{i}")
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
    program = ["node", str(ROOT / "tests/harness/web.mjs"), "p.js"] if "web" in flags else [str(folder / "p")]
    status, output, errors = run(program, folder)
    if status != 0:
        return f"ends with {status}: {errors.strip()[:400]}", ""
    return None, output


def build_c(options, folder):
    """Builds and runs p.c, like build. Without optimizations, C compilers have fewer
    bugs of their own."""
    status, _, errors = run([options.cc, *C_FLAGS, "p.cc", "-o", "c", "-lm"], folder)
    if status != 0:
        return f"does not build with {options.cc}: {errors.strip()[:400]}", ""
    status, output, _ = run([str(folder / "c")], folder)
    return (f"ends with {status} in C", "") if status != 0 else (None, output)


def profiles(options):
    if options.web:
        return [["--debug", "--target", "web"], ["-O", "--target", "web"]]
    return [["--debug"]] + [["-O", "--cpu", cpu] for cpu in options.cpu]


def write_project(folder, lines):
    (folder / "baf.toml").write_text("name = 'fuzz'\n")
    (folder / "p.baf").write_text(source(lines, 0))
    (folder / "p.cc").write_text(source(lines, 1))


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
    names = ["small.baf", "small.cc"] if with_c else ["small.baf"]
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
    parser.add_argument("--web", action="store_true", help="check builds for the web, which run in Node")
    parser.add_argument("--reduce", type=int, metavar="SEED", help="make the program of a seed that fails smaller")
    parser.add_argument("--baf", default=str(ROOT / "build/baf"), help="the compiler to check")
    parser.add_argument("--cc", default="cc", help="the C compiler, Clang or GCC")
    options = parser.parse_args()
    options.baf = str(Path(options.baf).resolve())
    options.cpu = options.cpu or ["generic"]
    return 0 if (reduce(options) if options.reduce is not None else search(options)) else 1


if __name__ == "__main__":
    sys.exit(main())
