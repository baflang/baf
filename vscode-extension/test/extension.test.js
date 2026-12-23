const assert = require("node:assert/strict");
const { spawn } = require("node:child_process");
const fsSync = require("node:fs");
const fs = require("node:fs/promises");
const os = require("node:os");
const path = require("node:path");
const { test } = require("node:test");
const { pathToFileURL } = require("node:url");
const { registerSuiteFeatures, resolveTooling, suiteKind } = require("../extension");

class Range {
  constructor(start, end) {
    Object.assign(this, { start, end });
  }
}

test("suite CodeLens commands run the selected file or its package", async () => {
  const pkg = path.resolve("example package");
  const saved = [];
  function document(name) {
    const fsPath = path.join(pkg, name);
    return {
      languageId: "baf", uri: { fsPath, scheme: "file" }, isDirty: true,
      async save() { saved.push(name); this.isDirty = false; return true; },
    };
  }
  const selected = document("suite.test.baf");
  const sibling = document("other.test.baf");
  const benchmark = document("suite.bench.baf");
  const benchmarkSibling = document("other.bench.baf");
  const source = document("source.baf");
  const commands = new Map();
  const terminals = [];
  let provider;
  const vscode = {
    Range,
    CodeLens: class { constructor(range, command) { Object.assign(this, { range, command }); } },
    languages: { registerCodeLensProvider(_, value) { provider = value; } },
    commands: { registerCommand(name, handler) { commands.set(name, handler); } },
    workspace: {
      textDocuments: [source, selected, sibling, benchmark, benchmarkSibling],
      getConfiguration: () => ({ get: (_, fallback) => fallback }),
      getWorkspaceFolder: () => undefined,
    },
    window: {
      activeTextEditor: { document: sibling },
      createTerminal(options) {
        const terminal = { ...options, show() {}, sendText(text) { this.text = text; } };
        terminals.push(terminal);
        return terminal;
      },
    },
  };
  registerSuiteFeatures(vscode);
  assert.deepEqual(provider.provideCodeLenses(source), []);
  const tests = provider.provideCodeLenses(selected);
  const benchmarks = provider.provideCodeLenses(benchmark);
  assert.deepEqual(tests.map(({ command }) => command.command), ["baf.testFile", "baf.test"]);
  assert.deepEqual(benchmarks.map(({ command }) => command.command), ["baf.benchFile", "baf.bench"]);
  for (const { command } of [...tests, ...benchmarks]) {
    await commands.get(command.command)(...command.arguments);
  }
  assert.deepEqual(terminals.map(({ text }) => text), [
    `baf test "${selected.uri.fsPath}"`,
    `baf test "${pkg}" --no-recursive`,
    `baf bench "${benchmark.uri.fsPath}"`,
    `baf bench "${pkg}" --no-recursive`,
  ]);
  assert.ok(terminals.every(({ cwd }) => cwd === pkg));
  assert.deepEqual(saved, ["source.baf", "suite.test.baf", "other.test.baf", "suite.bench.baf", "other.bench.baf"]);
});

test("the compiler is build/baf of the workspace, or else the installed one", async (t) => {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), "baf-tooling-"));
  t.after(() => fs.rm(root, { recursive: true, force: true }));
  const vscode = { workspace: {
    getConfiguration: () => ({ get: (_, fallback) => fallback }),
    getWorkspaceFolder: () => ({ uri: { fsPath: root } }),
  } };
  const uri = { fsPath: path.join(root, "main.baf") };
  // Older checkouts built the compiler here, and may still have it.
  await fs.mkdir(path.join(root, "build", "compiler"), { recursive: true });
  await fs.writeFile(path.join(root, "build", "compiler", "baf"), "");
  assert.equal(resolveTooling(uri, vscode).compilerPath, "baf");
  await fs.writeFile(path.join(root, "build", "baf"), "");
  assert.equal(resolveTooling(uri, vscode).compilerPath, path.join(root, "build", "baf"));
});

test("suiteKind identifies test and bench files", () => {
  assert.equal(suiteKind("foo.test.baf"), "test");
  assert.equal(suiteKind("foo.bench.baf"), "bench");
  assert.equal(suiteKind("foo.baf"), undefined);
});

test("baf lsp advertises and serves core language features", async (t) => {
  const repoRoot = path.resolve(__dirname, "..", "..");
  const compiler = path.join(repoRoot, "build", "baf");
  if (!fsSync.existsSync(compiler)) {
    t.skip("build/baf is not built");
    return;
  }
  const root = await fs.mkdtemp(path.join(os.tmpdir(), "baf-lsp-ext-"));
  t.after(() => fs.rm(root, { recursive: true, force: true }));
  await fs.writeFile(path.join(root, "baf.toml"), 'name = "demo"\n');
  const mainPath = path.join(root, "main.baf");
  const mainSrc = [
    "// Adds two numbers.",
    "fn add(a i64, b i64) i64 {",
    "\treturn a + b",
    "}",
    "",
    "fn main() void {",
    "\tx := add(1, 2)",
    "\t_ = x",
    "}",
    "",
  ].join("\n");
  await fs.writeFile(mainPath, mainSrc);

  const child = spawn(compiler, ["lsp"], {
    cwd: root,
    env: { ...process.env, BAF_STD_DIR: path.join(repoRoot, "std") },
  });
  t.after(() => child.kill());

  let buffer = Buffer.alloc(0);
  const waiters = new Map();
  child.stdout.on("data", (chunk) => {
    buffer = Buffer.concat([buffer, chunk]);
    for (;;) {
      const sep = buffer.indexOf("\r\n\r\n");
      if (sep < 0) return;
      const header = buffer.slice(0, sep).toString("utf8");
      const match = /Content-Length:\s*(\d+)/i.exec(header);
      if (!match) return;
      const len = Number(match[1]);
      if (buffer.length < sep + 4 + len) return;
      const body = JSON.parse(buffer.slice(sep + 4, sep + 4 + len).toString("utf8"));
      buffer = buffer.slice(sep + 4 + len);
      if (body.id !== undefined && waiters.has(body.id)) {
        const resolve = waiters.get(body.id);
        waiters.delete(body.id);
        resolve(body);
      }
    }
  });

  let nextId = 1;
  function send(msg) {
    const json = JSON.stringify(msg);
    child.stdin.write(`Content-Length: ${Buffer.byteLength(json)}\r\n\r\n${json}`);
  }
  function request(method, params) {
    const id = nextId++;
    return new Promise((resolve) => {
      waiters.set(id, resolve);
      send({ jsonrpc: "2.0", id, method, params });
    });
  }

  const init = await request("initialize", { rootUri: pathToFileURL(root).href, capabilities: {} });
  const caps = init.result.capabilities;
  assert.equal(caps.hoverProvider, true);
  assert.equal(caps.definitionProvider, true);
  assert.equal(caps.typeDefinitionProvider, true);
  assert.equal(caps.implementationProvider, true);
  assert.equal(caps.referencesProvider, true);
  assert.equal(caps.documentSymbolProvider, true);
  assert.equal(caps.workspaceSymbolProvider, true);
  assert.equal(caps.renameProvider.prepareProvider, true);
  assert.ok(caps.signatureHelpProvider.triggerCharacters.includes("("));
  assert.ok(caps.completionProvider.triggerCharacters.includes("."));
  assert.equal(caps.semanticTokensProvider.full, true);
  assert.equal(caps.textDocumentSync.change, 2);

  send({ jsonrpc: "2.0", method: "initialized", params: {} });
  const uri = pathToFileURL(mainPath).href;
  send({ jsonrpc: "2.0", method: "textDocument/didOpen", params: {
    textDocument: { uri, languageId: "baf", version: 1, text: mainSrc },
  } });

  const hover = await request("textDocument/hover", { textDocument: { uri }, position: { line: 6, character: 7 } });
  assert.match(hover.result.contents.value, /fn add\(a i64, b i64\) i64/);
  assert.match(hover.result.contents.value, /Adds two numbers\./);

  const sig = await request("textDocument/signatureHelp", { textDocument: { uri }, position: { line: 6, character: 13 } });
  assert.equal(sig.result.activeParameter, 1);
  assert.equal(sig.result.signatures[0].label, "fn add(a i64, b i64) i64");

  const def = await request("textDocument/definition", { textDocument: { uri }, position: { line: 6, character: 7 } });
  assert.equal(def.result.range.start.line, 1);

  await request("shutdown", null);
  send({ jsonrpc: "2.0", method: "exit", params: null });
});
