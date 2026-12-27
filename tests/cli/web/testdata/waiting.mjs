// Calls the program in testdata/waiting, which waits for promises.
import assert from "node:assert/strict";
import { start } from "./waiting.js";

const wait = (milliseconds) => new Promise((resolve) => setTimeout(resolve, milliseconds));
let program;
let ticks = 0;
let callbacks = [];
const functions = {
	later: async (text, milliseconds) => {
		if (milliseconds) {
			await wait(milliseconds);
		}
		return text;
	},
	number: (x) => Promise.resolve(x),
	nothing: async () => {},
	rejects: (text) => Promise.reject(new Error(text)),
	throws: () => {
		throw new TypeError("at once");
	},
	not_a_promise: () => new Uint8Array(3),
	wrong_type: async () => 5,
	calls_back: (depth) => {
		// Both kinds of calls, while the program is in one that can wait.
		program.note("sync" + depth);
		if (depth > 0) {
			callbacks.push(program.nested(depth - 1));
		}
	},
};
const lines = [];
const errors = [];
// The most frequent collections find the most mistakes.
const env = { BAF_GC_GOAL: "1", BAF_GC_VERIFY: "1" };
const options = { env, stdout: (line) => lines.push(line), stderr: (line) => errors.push(line) };
const launch = async () => (program = await start(functions, options));

await launch();
assert.deepEqual(lines, ["main starts", "main ends"]);

// Many calls at once, with collections between them.
const expected = (prefix, rounds) =>
	Array.from({ length: rounds }, (_, i) => `${prefix}${i}=${prefix}${i}!`).join(";");
const calls = Array.from({ length: 40 }, (_, i) => program.joined("p" + i + "-", 5 + (i % 7)));
const timer = setInterval(() => program.allocate(), 1);
assert.deepEqual(await Promise.all(calls), calls.map((_, i) => expected("p" + i + "-", 5 + (i % 7))));
clearInterval(timer);

const data = await Promise.all([1, 1000, 100000, 0].map((count) => program.bytes_after(count)));
assert.deepEqual(data.map((one) => one.length), [1, 1000, 100000, 0]);
assert.ok(data[2].every((byte, i) => byte === (i & 255)));
assert.equal(await program.sum(1.5, 2, true), 3.5);
assert.equal(await program.never_waits(), 7);
assert.equal(await program.plain(), 3);
assert.ok(program.never_waits() instanceof Promise);
await assert.rejects(program.sum("1", 2, true), /expected a number, not string/);

const states = await Promise.all([20, 5, 12].map((time, i) => program.state("s" + i, time)));
assert.deepEqual(states, ["s0 s0 deferred s0", "s1 s1 deferred s1", "s2 s2 deferred s2"]);

assert.deepEqual(await Promise.all([0, 1, 2, 3].map((kind) => program.contained(kind))), [
	"cleanup after panic: JavaScript function failed: Error: no luck",
	"cleanup after panic: JavaScript function failed: TypeError: at once",
	"cleanup after panic: JavaScript function failed: TypeError: expected a string, not 5",
	"cleanup after panic: own",
]);

// Sleeping lets JavaScript go on.
const ticking = setInterval(() => ticks++, 2);
assert.ok((await program.naps(60)) >= 59);
clearInterval(ticking);
assert.ok(ticks > 5, "JavaScript ran " + ticks + " times");

assert.equal(await program.nested(3), 6);
assert.deepEqual(await Promise.all(callbacks), [6, 6, 6].slice(0, callbacks.length));
while (callbacks.length < 3) {
	await wait(1);
}
await Promise.all(callbacks);
assert.equal(program.notes(), "sync3,sync2,sync1,sync0");

assert.match(program.cannot_wait(), /cannot wait for a promise in a function that JavaScript calls without waiting for it/);
assert.equal(await program.recurses(500), (await program.recurses(500)));
assert.deepEqual(errors, []);

// What ends the program, and with it the calls that wait.
const waiting = program.joined("x", 3);
await assert.rejects(program.fails(), { name: "BafError", message: "panic: gone" });
await assert.rejects(waiting, { message: "panic: gone" });
assert.throws(() => program.notes(), /the program has ended/);
await assert.rejects(program.never_waits(), /the program has ended/);

await launch();
await assert.rejects(program.recurses(1000000), /panic: stack overflow|Maximum call stack|too much recursion/);
await launch();
const locks = [program.locks(), program.locks()];
await assert.rejects(locks[1], /panic: deadlock/);
await assert.rejects(locks[0], /panic: deadlock/);
await launch();
await program.locks();
await program.locks();
console.log("ok");
