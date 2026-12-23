const assert = require("node:assert/strict");
const path = require("node:path");
const fs = require("node:fs/promises");
const os = require("node:os");
const { test } = require("node:test");
const { registerSuiteFeatures, resolveTooling } = require("../extension");
const { indexSource } = require("../symbols");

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

test("assembly functions are symbols", () => {
  const index = indexSource('asm fn cpuid(leaf u32) void {\n\t"cpuid"\n\t"retq"\n}\n\nfn after() void {}\n');
  const functions = index.symbols.filter(({ kind }) => kind === "Function");
  assert.deepEqual(functions.map(({ signature }) => signature), ["asm fn cpuid(leaf u32) void", "fn after() void"]);
});
