const assert = require("node:assert/strict");
const path = require("node:path");
const { test } = require("node:test");
const { parseDiagnostics, registerSuiteFeatures } = require("../extension");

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

test("heap escape reports use the hint severity alongside warnings and errors", () => {
  const file = path.resolve("example.baf");
  const vscode = {
    Position, Range, DiagnosticSeverity: { Error: 0, Warning: 1, Information: 2, Hint: 3 },
    Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
  };
  const result = parseDiagnostics([
    `${file}:1:4: hint: variable 'value' escapes to heap (stack lifetime could not be proven)`,
    `${file}:2:2: warning: warning message`,
    `${file}:3:1: error: error message`,
  ].join("\n"), file, vscode, new Map([[file, { file, lines: ["é value"] }]]));
  const [hint, warning, error] = result.get(file);
  assert.equal(hint.severity, vscode.DiagnosticSeverity.Hint);
  assert.equal(hint.range.start.character, 2);
  assert.match(hint.message, /escapes to heap/);
  assert.equal(warning.severity, vscode.DiagnosticSeverity.Warning);
  assert.equal(error.severity, vscode.DiagnosticSeverity.Error);
});
