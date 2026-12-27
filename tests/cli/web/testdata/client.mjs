// Calls the program in testdata/client, whose requests use fetch, with a local server.
import assert from "node:assert/strict";
import http from "node:http";
import zlib from "node:zlib";
import { start } from "./client.js";

const big = Buffer.alloc(3000000, "0123456789");
let stopped = 0;
const server = http.createServer(async (request, response) => {
	const chunks = [];
	for await (const chunk of request) {
		chunks.push(chunk);
	}
	const body = Buffer.concat(chunks).toString();
	const path = request.url;
	response.setHeader("Content-Type", "text/plain");
	if (path === "/user") {
		response.end('{"name":"Ada","age":36}');
	} else if (path === "/echo") {
		response.end(request.method + " " + request.headers["x-test"] + " " + body);
	} else if (path === "/moved") {
		response.writeHead(302, { Location: "/echo" }).end();
	} else if (path === "/missing") {
		response.writeHead(404).end("nothing here");
	} else if (path === "/empty") {
		response.writeHead(204).end();
	} else if (path === "/zipped") {
		response.setHeader("Content-Encoding", "gzip");
		response.end(zlib.gzipSync("was compressed"));
	} else if (path === "/big") {
		response.end(big);
	} else if (path === "/broken") {
		response.writeHead(200, { "Content-Length": 100 });
		response.write("part", () => response.destroy());
	} else if (path === "/stalls" || path === "/endless") {
		response.on("close", () => stopped++);
		response.write("part");
	} // Others get no answer.
});
await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
const base = "http://127.0.0.1:" + server.address().port;
const program = await start();

assert.equal(await program.user(base + "/user"), "Ada is 36");
assert.deepEqual(
	await Promise.all(Array.from({ length: 50 }, () => program.user(base + "/user"))), Array(50).fill("Ada is 36"),
);
assert.match(await program.user("http://127.0.0.1:1/"), /^error: GET "http:\/\/127.0.0.1:1\/": http: fetch failed/);
assert.match(await program.user("ftp://x/"), /unsupported URL scheme/);
assert.match(await program.user(base + "/missing"), /^error: json: /);

const text = (rest) => "type=text/plain " + rest;
assert.equal(await program.send("GET", base + "/echo", ""), "200 OK " + text("length=13 url=/echo body=GET from Baf "));
assert.equal(await program.send("POST", base + "/echo", "héllo"), "200 OK " + text("length=20 url=/echo body=POST from Baf héllo"));
assert.equal(await program.send("DELETE", base + "/echo", ""), "200 OK " + text("length=16 url=/echo body=DELETE from Baf "));
assert.equal(await program.send("GET", base + "/missing", ""), "404 Not Found " + text("length=-1 url=/missing body=nothing here"));
assert.equal(await program.send("GET", base + "/empty", ""), "204 No Content " + text("length=0 url=/empty body="));
assert.equal(await program.send("GET", base + "/zipped", ""), "200 OK " + text("length=-1 url=/zipped body=was compressed"));
assert.equal(await program.send("GET", base + "/moved", ""), "200 OK " + text("length=13 url=/echo body=GET from Baf "));
assert.match(await program.no_redirects(base + "/moved"), /^302 Found .* to \/echo$/);

const sum = big.reduce((total, byte) => total + byte, 0);
assert.equal(await program.stream(base + "/big"), `3000000 true ${sum}`);
assert.match(await program.stream(base + "/broken"), /^http: /);
assert.match(await program.limited(base + "/big"), /exceeds|larger|limit|10 bytes/);

assert.match(await program.slow(base + "/never", "client"), /^true GET .*deadline exceeded/);
assert.match(await program.slow(base + "/never", "header"), /^true GET .*waiting for the response header/);
assert.match(await program.slow(base + "/never", "scope"), /^true .*deadline exceeded/);
assert.match(await program.slow(base + "/stalls", "stall"), /^true .*reading the response body/);
assert.match(await program.slow(base + "/stalls", "client"), /^true .*deadline exceeded/);
assert.match(await program.slow(base + "/stalls", "scope"), /^true .*deadline exceeded/);
assert.equal(await program.slow(base + "/user", "scope"), "no error");
assert.equal(await program.closes_early(base + "/endless"), "http: read on closed response body");
await new Promise((resolve) => setTimeout(resolve, 50));
assert.equal(stopped, 4, "the server sees that responses are not wanted any more");

assert.match(program.unwaited(base + "/user"), /cannot wait for a promise/);
assert.equal(await program.user(base + "/user"), "Ada is 36");
server.closeAllConnections();
server.close();
console.log("ok");
