const { execFile } = require("node:child_process");
const fs = require("node:fs");
const path = require("node:path");

const DIAG_LINE_RE = /^(.+):(\d+):(\d+):\s+(error|warning|hint):\s+(.+)$/;
const CHANGE_DELAY = 250;
const MAX_PARALLEL_CHECKS = 4;

function parseDiagnosticLine(line) {
  const match = DIAG_LINE_RE.exec(line.trimEnd());
  if (!match) return null;
  const [, file, lineStr, colStr, level, message] = match;
  return { file, line: Math.max(0, Number(lineStr) - 1), col: Math.max(0, Number(colStr) - 1), level, message };
}

function parseDiagnostics(output, fallbackPath, vscode, snapshots = new Map()) {
  const byFile = new Map();
  const baseDir = path.dirname(fallbackPath);
  for (const rawLine of output.split(/\r?\n/)) {
    const parsed = parseDiagnosticLine(rawLine);
    if (!parsed) continue;
    const file = path.resolve(baseDir, parsed.file);
    const snapshot = snapshots.get(file);
    const line = snapshot?.lines[parsed.line];
    const column = line === undefined ? parsed.col : Buffer.from(line).subarray(0, parsed.col).toString("utf8").length;
    const pos = new vscode.Position(parsed.line, column);
    const severity = {
      error: vscode.DiagnosticSeverity.Error,
      warning: vscode.DiagnosticSeverity.Warning,
      hint: vscode.DiagnosticSeverity.Hint,
    }[parsed.level];
    const diagnostic = new vscode.Diagnostic(new vscode.Range(pos, pos), parsed.message, severity);
    diagnostic.source = "baf";
    const target = snapshot?.file ?? file;
    if (!byFile.has(target)) byFile.set(target, []);
    byFile.get(target).push(diagnostic);
  }
  return byFile;
}

function isBafFile(doc) {
  return doc.languageId === "baf" && doc.uri.scheme === "file";
}

function registerDiagnostics(vscode, resolveTooling) {
  const collection = vscode.languages.createDiagnosticCollection("baf");
  const entries = new Map();
  const queued = new Map();
  const published = new Set();
  let running = 0;
  let timer;
  let disposed = false;

  function key(doc) {
    return doc.uri.toString();
  }

  function setting(doc, name) {
    return vscode.workspace.getConfiguration("baf", doc.uri).get(name, true);
  }

  function publish() {
    const files = new Map();
    for (const { result } of entries.values()) {
      for (const [file, diagnostics] of result ?? []) {
        if (!files.has(file)) files.set(file, new Map());
        for (const diag of diagnostics) {
          const { line, character } = diag.range.start;
          files.get(file).set(JSON.stringify([line, character, diag.severity, diag.message]), diag);
        }
      }
    }
    const updates = [];
    for (const file of published) {
      if (!files.has(file)) updates.push([vscode.Uri.file(file), undefined]);
    }
    published.clear();
    for (const [file, diagnostics] of files) {
      updates.push([vscode.Uri.file(file), [...diagnostics.values()]]);
      published.add(file);
    }
    collection.set(updates);
  }

  function run(entry, legacy = false, reportEscapes = true) {
    const { doc } = entry;
    const version = doc.version;
    const file = doc.uri.fsPath;
    const { compilerPath, env, cwd } = resolveTooling(doc.uri, vscode);
    if (legacy && doc.isDirty) return;

    const snapshots = new Map();
    const overlays = {};
    for (const open of vscode.workspace.textDocuments) {
      if (!isBafFile(open)) continue;
      const name = open.uri.fsPath;
      const source = open.getText();
      const snapshot = { file: name, lines: source.split(/\r?\n/) };
      snapshots.set(name, snapshot);
      try {
        snapshots.set(fs.realpathSync.native(name), snapshot);
      } catch {
        // A file buffer may have no on-disk counterpart yet.
      }
      if (open.isDirty || open === doc) overlays[name] = source;
    }

    const args = ["check", file];
    if (!legacy) args.push("--overlay");
    if (reportEscapes) args.push("--report-escapes");
    running++;
    const child = execFile(compilerPath, args, { env, cwd, timeout: 20000 }, (error, stdout, stderr) => {
      running--;
      const current = entry.child === child && !disposed;
      if (current) {
        entry.child = undefined;
      }
      if (current && version === doc.version) {
        const combined = [stderr, stdout].filter(Boolean).join("\n");
        if (!legacy && error && combined.includes("unknown flag '--overlay'")) {
          run(entry, true, reportEscapes);
        } else if (reportEscapes && error && combined.includes("unknown flag '--report-escapes'")) {
          run(entry, legacy, false);
        } else if (error?.code !== "ENOENT") {
          const result = parseDiagnostics(combined, file, vscode, snapshots);
          if (error && ![...result.values()].some((diagnostics) =>
            diagnostics.some((diag) => diag.severity === vscode.DiagnosticSeverity.Error))) {
            const diag = new vscode.Diagnostic(new vscode.Range(0, 0, 0, 0), combined.trim() || error.message,
              vscode.DiagnosticSeverity.Error);
            diag.source = "baf";
            result.set(file, [...(result.get(file) ?? []), diag]);
          }
          entry.result = result;
          publish();
        }
      }
      drain();
    });
    entry.child = child;
    child.stdin.on("error", () => {});
    child.stdin.end(legacy ? undefined : JSON.stringify(overlays));
  }

  function stop(entry) {
    const child = entry.child;
    entry.child = undefined;
    child?.kill();
  }

  function drain() {
    if (disposed || timer) return;
    while (running < MAX_PARALLEL_CHECKS && queued.size) {
      const [id, entry] = queued.entries().next().value;
      queued.delete(id);
      run(entry);
    }
  }

  function enqueue(doc) {
    const id = key(doc);
    const entry = entries.get(id) ?? {};
    stop(entry);
    entry.doc = doc;
    entries.set(id, entry);
    queued.set(id, entry);
  }

  function check(doc) {
    if (!isBafFile(doc)) return;
    enqueue(doc);
    clearTimeout(timer);
    timer = undefined;
    drain();
  }

  function changed(doc) {
    if (!isBafFile(doc) || !setting(doc, "checkOnChange")) return;
    const automatic = vscode.workspace.textDocuments.filter((open) =>
      open !== doc && isBafFile(open) && setting(open, "checkOnChange"));
    // A buffer can change the diagnostics of any package importing it. Recheck
    // open files using the current set of dirty buffers.
    if (!doc.isClosed) enqueue(doc);
    for (const open of automatic) enqueue(open);
    if (!queued.size) return;
    clearTimeout(timer);
    timer = setTimeout(() => {
      timer = undefined;
      drain();
    }, CHANGE_DELAY);
  }

  const subscriptions = [
    vscode.workspace.onDidChangeTextDocument((event) => {
      if (event.contentChanges.length) changed(event.document);
    }),
    vscode.workspace.onDidOpenTextDocument((doc) => {
      if (isBafFile(doc) && setting(doc, "checkOnSave")) check(doc);
    }),
    vscode.workspace.onDidSaveTextDocument((doc) => {
      if (isBafFile(doc) && setting(doc, "checkOnSave")) check(doc);
      if (doc.uri.scheme === "file" && path.basename(doc.uri.fsPath) === "baf.toml") {
        for (const open of vscode.workspace.textDocuments) {
          if (isBafFile(open) && setting(open, "checkOnSave")) check(open);
        }
      }
    }),
    vscode.workspace.onDidCloseTextDocument((doc) => {
      if (!isBafFile(doc)) return;
      const id = key(doc);
      const entry = entries.get(id);
      if (entry) {
        stop(entry);
        queued.delete(id);
        entries.delete(id);
        publish();
      }
      changed(doc);
    }),
  ];
  for (const doc of vscode.workspace.textDocuments) {
    if (isBafFile(doc) && setting(doc, "checkOnSave")) enqueue(doc);
  }
  drain();

  return {
    check,
    dispose() {
      disposed = true;
      clearTimeout(timer);
      for (const entry of entries.values()) stop(entry);
      for (const subscription of subscriptions) subscription.dispose();
      collection.dispose();
    },
  };
}

module.exports = { parseDiagnosticLine, parseDiagnostics, registerDiagnostics };
