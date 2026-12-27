// Calls the program in testdata/callbacks, which gives functions to JavaScript.
import assert from "node:assert/strict";
import v8 from "node:v8";
import vm from "node:vm";
import { start } from "./callbacks.js";

v8.setFlagsFromString("--expose-gc");
const collect = vm.runInNewContext("gc");
const settled = async () => {
	for (let i = 0; i < 5; i++) {
		collect();
		await new Promise((done) => setTimeout(done, 5));
	}
};

globalThis.held = [];
globalThis.work = [];
const lines = [];
const run = (env) => start({}, { env, stdout: (line) => lines.push(line), stderr: () => {} });
const event = (name, detail) => new CustomEvent(name, { detail, cancelable: true });

for (const env of [{}, { BAF_GC_GOAL: "1", BAF_GC_VERIFY: "1" }]) {
	lines.length = 0;
	const program = await run(env);
	assert.deepEqual(lines, [
		"aaabnn", "é 6 -5 true 0.5 object!", "expected an integer from -128 to 127, not 300",
		"true false true false", "hey1,hey2",
	]);

	const target = new EventTarget();
	program.watch(target);
	assert.equal(target.dispatchEvent(event("add", 2)), false);
	await settled(); // Only the target refers to the listeners.
	target.dispatchEvent(event("add", 3));
	assert.equal(program.seen(), "5 2 3");
	assert.equal(program.unwatch(target), 2);
	assert.equal(target.dispatchEvent(event("add", 4)), true);
	assert.equal(program.seen(), "9 2 3 4");
	assert.equal(program.dynamic(target), "1 0 a1");

	assert.equal(program.swallows(2000), true);

	// The part before the first wait runs at once, and events do not wait for each other.
	program.watch_waiting(target);
	assert.equal(target.dispatchEvent(event("wait", 1)), false);
	target.dispatchEvent(event("wait", 4));
	assert.equal(program.seen(), "9 2 3 4");
	await Promise.all(work.splice(0));
	assert.equal(program.seen(), "9 2 3 4 xxxx4 x1");
	assert.equal(await program.both(), "11,12");

	program.hold_many(300);
	await settled();
	assert.equal(program.use_held(), 300 * 299);
	held.length = 0;
	const add = program.accumulator(5);
	const other = await program.accumulator_later(100);
	await settled();
	program.hold_many(300);
	assert.equal(program.use_held(), 300 * 299);
	assert.deepEqual([add(1), other(1), add(2), other(2)], [6, 101, 8, 103]);
	held.length = 0;

	// What functions refer to is free once JavaScript has dropped them.
	await settled();
	const before = program.used_bytes();
	program.hold_large(50);
	assert.ok(program.used_bytes() - before > 5_000_000);
	await settled();
	assert.equal(program.use_held(), 25 * 49);
	held.length = 0;
	await settled();
	const after = program.used_bytes();
	assert.ok(after - before < 1_000_000, `${after - before} bytes are still in use`);

	assert.throws(() => program.waits_wrongly(), /cannot wait for a promise .*'async fn'/);
	assert.throws(() => program.seen(), /the program has ended/);
	const failing = await run(env);
	assert.throws(() => failing.rejects(), /panic: inside of JavaScript/);
	assert.throws(() => failing.accumulator(1), /the program has ended/);
}

// An error in a listener reaches JavaScript like one of its own listeners.
const failing = await run({});
const target = new EventTarget();
failing.panics(target);
const caught = new Promise((done) => process.once("uncaughtException", done));
target.dispatchEvent(event("panic", 0));
assert.match((await caught).message, /in a listener/);
console.log("ok");
