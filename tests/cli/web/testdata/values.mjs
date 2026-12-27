// Calls the program in testdata/values, which refers to values of JavaScript.
import assert from "node:assert/strict";
import v8 from "node:v8";
import vm from "node:vm";
import { start } from "./values.js";

v8.setFlagsFromString("--expose-gc");
const collect = vm.runInNewContext("gc");

let live = 0;
const registry = new FinalizationRegistry(() => live--);
globalThis.Item = class {
	constructor(id) {
		this.id = id;
		live++;
		registry.register(this);
	}
};

const lines = [];
const errors = [];
const given = (name) => ({ id: name.length });
const run = (env) => start({ given }, { env, stdout: (line) => lines.push(line), stderr: (line) => errors.push(line) });
const settled = async () => {
	for (let i = 0; i < 5; i++) {
		collect();
		await new Promise((done) => setTimeout(done, 5));
	}
};

for (const env of [{}, { BAF_GC_GOAL: "1", BAF_GC_VERIFY: "1" }]) {
	lines.length = 0;
	const program = await run(env);
	assert.deepEqual(lines, [
		"item 7 1 6.5", "4 true", "4 b true true true", "3+b+true+", '{"name":"thing"}', "1970-01-01T00:00:00.000Z true",
		"255", "97,98,99", "true false",
	]);

	// The heap hardly grows, so the number of values has to cause collections.
	const count = env.BAF_GC_GOAL ? 30000 : 200000;
	assert.equal(program.churn(count, 100), 0);
	await settled();
	assert.ok(live >= count / 100 && live < count / 2, `${live} of ${count} items are in use`);
	program.drop_all();
	// This overwrites what the first calls left on the stack, where the collector looks too.
	program.churn(1, 1);
	program.drop_all();
	await settled();
	assert.ok(live < 100, `${live} items are in use after the last collection`);

	const item = new Item(5);
	assert.equal(program.pass(item), item);
	assert.equal(program.pass("text"), "text");
	assert.equal(program.pass(0), 0);
	assert.equal(program.pass(undefined), null);
	assert.deepEqual([program.is_nil(null), program.is_nil(undefined), program.is_nil(false)], [true, true, false]);

	const calls = Array.from({ length: 20 }, (_, i) => ({ value: { i }, id: i }));
	const results = await Promise.all(calls.map(({ value, id }) => program.passes_later(value, id)));
	results.forEach((result, i) => assert.equal(result, calls[i].value));

	await assert.rejects((await run(env)).fails_later(), /JavaScript function failed: Error: no luck/);
	const failing = await run(env);
	assert.throws(() => failing.fails(item), /JavaScript function failed: TypeError: .*here/);
}
console.log("ok");
