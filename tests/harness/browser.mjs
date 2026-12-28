// Lets Node run stripped programs for the web, which only have code for browsers:
//   node --import browser.mjs script.mjs
// Those load their module with fetch, which does not read files in Node.
import { readFile } from "node:fs/promises";

const fetch_other = globalThis.fetch;

globalThis.fetch = async (url, options) => {
	if (!String(url).startsWith("file:")) {
		return fetch_other(url, options);
	}
	return new Response(await readFile(new URL(url)), { headers: { "Content-Type": "application/wasm" } });
};
