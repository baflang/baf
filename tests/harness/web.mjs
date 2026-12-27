// Runs a program for the web in Node as if it were an executable:
//   node web.mjs program.js [argument...]
import { pathToFileURL } from "node:url";

const [file, ...args] = process.argv.slice(2);
const { start } = await import(pathToFileURL(file));
// Settings of the runtime and variables of tests.
const env = Object.fromEntries(Object.entries(process.env).filter(([name]) => name.startsWith("BAF_")));
try {
	await start({}, { args, env });
} catch (error) {
	if (error?.name !== "BafError") {
		console.error(error);
	}
	process.exitCode = error?.code ?? 99;
}
