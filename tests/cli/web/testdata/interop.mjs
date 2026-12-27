// Calls the program in testdata/interop from JavaScript.
import assert from "node:assert/strict";
import { start } from "./interop.js";

const lines = [];
const errors = [];
let program;
const functions = {
	shout: (text) => text.toUpperCase() + "!",
	sum: (a, b, c, d, e) => a + b + c + (d === true ? 1 : 0) + e,
	reversed: (data) => data.toReversed(),
	again: (depth) => program.recurse(depth),
	fails: () => {
		throw new TypeError("nope");
	},
	returns: (kind) => [128, 1.5, "1", undefined, null, {}][kind],
};
const options = {
	args: ["first", "zwölf"],
	env: { NAME: "wörld" },
	stdout: (line) => lines.push(line),
	stderr: (line) => errors.push(line),
};

await assert.rejects(start({}, options), /needs the JavaScript functions shout, sum, reversed, again, fails, returns/);
program = await start(functions, options);
assert.deepEqual(lines, [
	"HÉLLO ✓!", "-1000000001.5", "3", "255", "wörld first,zwölf", "true", "true", "no new line",
]);

assert.equal(program.render("x", 3), "x-0,x-1,x-2");
for (let i = 0; i < 20000; i++) {
	const [a, b, c] = ["ä" + i, "b".repeat(i % 300), i % 100];
	assert.equal(program.join(a, b, new Uint8Array(c).fill(67)), a + "|" + b + "|" + "C".repeat(c));
}
assert.equal(program.rendered(), 1);

const same = {
	echo_u8: [0, 255], echo_i8: [-128, 127], echo_i16: [-32768, 32767], echo_u32: [0, 4294967295],
	echo_i64: [Number.MIN_SAFE_INTEGER, -1, Number.MAX_SAFE_INTEGER], echo_u64: [0, Number.MAX_SAFE_INTEGER],
	echo_f32: [1.5, -Infinity, NaN], echo_bytes: [new Uint8Array(0), new Uint8Array([1, 2])],
};
for (const [name, values] of Object.entries(same)) {
	for (const value of values) {
		assert.deepEqual(program[name](value), value);
	}
}
assert.equal(program.negate(true), false);
assert.equal(program.recurse(50), 50);

// Wrong arguments and results.
for (const [name, value] of [["echo_u8", 256], ["echo_u8", -1], ["echo_i8", 1.5], ["echo_u32", "1"], ["echo_f32", null],
	["echo_i64", 2 ** 53], ["negate", 1], ["echo_bytes", "x"], ["echo_bytes", [1]]]) {
	assert.throws(() => program[name](value), TypeError, name);
}
assert.throws(() => program.render(undefined, 1), /expected a string, not undefined/);
assert.throws(() => program.too_large(), RangeError);
for (let kind = 0; kind < 6; kind++) {
	assert.match(program.wrong_result(kind), /JavaScript function failed: TypeError: expected an integer from -128 to 127/);
}

// Panics, which only end the program if nothing contains them.
assert.match(program.contained(), /JavaScript function failed: TypeError: nope/);
assert.equal(program.element(1), 2);
assert.deepEqual(errors, []);
assert.throws(() => program.element(7), {
	name: "BafError", code: 1, message: "panic: index out of range [7] with length 3",
});
assert.match(errors.join("\n"), /at .*main\.baf:\d+:\d+ in element/);
assert.throws(() => program.element(1), /the program has ended/);

// Every start is a program of its own.
const [first, second] = [await start(functions, options), await start(functions, options)];
first.render("x", 1);
first.render("y", 1);
second.render("z", 1);
assert.deepEqual([first.rendered(), second.rendered()], [2, 1]);
console.log("ok");
