const assert = require("node:assert/strict");
const path = require("node:path");
const fs = require("node:fs/promises");
const os = require("node:os");
const { test } = require("node:test");
const { parseDiagnostics, registerSuiteFeatures, resolveTooling } = require("../extension");
const { indexSource } = require("../symbols");
const { registerFormatting } = require("../formatting");

class Position {
  constructor(line, character) {
    Object.assign(this, { line, character });
  }
}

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

test("diagnostics ignore heap escape hints and report warnings and errors", () => {
  const file = path.resolve("example.baf");
  const vscode = {
    Position, Range, DiagnosticSeverity: { Error: 0, Warning: 1, Information: 2, Hint: 3 },
    Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
  };
  const result = parseDiagnostics([
    `${file}:1:4: hint: variable 'value' escapes to heap (stack lifetime could not be proven)`,
    `${file}:1:4: warning: warning message`,
    `${file}:3:1: error: error message`,
  ].join("\n"), file, vscode, new Map([[file, { file, lines: ["é value"] }]]));
  const diagnostics = result.get(file);
  assert.equal(diagnostics.length, 2);
  const [warning, error] = diagnostics;
  assert.equal(warning.severity, vscode.DiagnosticSeverity.Warning);
  assert.equal(warning.range.start.character, 2);
  assert.equal(error.severity, vscode.DiagnosticSeverity.Error);
});

test("document formatting passes unsaved source to the compiler and returns a replacement", async (t) => {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), "baf-format-"));
  t.after(() => fs.rm(root, { recursive: true, force: true }));
  const compilerPath = path.join(root, "compiler");
  const file = path.join(root, "source file.baf");
  await fs.writeFile(file, "unchanged on disk");
  await fs.writeFile(compilerPath, String.raw`#!/usr/bin/env node
const fs = require("node:fs");
const args = process.argv.slice(2);
if (args[0] !== "fmt" || args[1] !== "--stdin" || args[2] !== ${JSON.stringify(file)}) process.exit(1);
const input = fs.readFileSync(0, "utf8");
if (input === "invalid") process.exit(1);
process.stdout.write(input.trim() + "\n");
`, { mode: 0o755 });
  let provider;
  const vscode = {
    Range,
    TextEdit: { replace: (range, newText) => ({ range, newText }) },
    languages: { registerDocumentFormattingEditProvider(_, value) { provider = value; } },
  };
  registerFormatting(vscode, () => ({ compilerPath, cwd: root, env: process.env }));
  const token = {
    isCancellationRequested: false,
    onCancellationRequested: () => ({ dispose() {} }),
  };
  const doc = {
    uri: { scheme: "file", fsPath: file }, version: 1,
    getText: () => "  fn f() void {}  ",
    positionAt: (offset) => new Position(0, offset),
  };

  const edits = await provider.provideDocumentFormattingEdits(doc, {}, token);
  assert.deepEqual(edits, [{
    range: new Range(new Position(0, 0), new Position(0, doc.getText().length)),
    newText: "fn f() void {}\n",
  }]);
  assert.equal(await fs.readFile(file, "utf8"), "unchanged on disk");
  doc.getText = () => "fn f() void {}\n";
  assert.deepEqual(await provider.provideDocumentFormattingEdits(doc, {}, token), []);
  doc.getText = () => "invalid";
  assert.deepEqual(await provider.provideDocumentFormattingEdits(doc, {}, token), []);
  assert.equal(require("../package.json").contributes.configurationDefaults["[baf]"]["editor.formatOnSave"], true);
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
