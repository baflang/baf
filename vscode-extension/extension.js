const fs = require("fs");
const path = require("path");

const { parseDiagnosticLine, parseDiagnostics, registerDiagnostics } = require("./diagnostics");
const { registerLanguageFeatures, suiteKind } = require("./language");
const { registerFormatting } = require("./formatting");

/**
 * Resolve compiler binary and optional BAF_STD_DIR / BAF_RUNTIME_LIB environment
 * overrides from VS Code settings or the current workspace layout.
 */
function resolveTooling(docUri, vscodeApi) {
  const cfg = vscodeApi.workspace.getConfiguration("baf", docUri);
  let compilerPath = (cfg.get("compilerPath", "baf") || "baf").trim();
  let stdDir = (cfg.get("stdDir", "") || "").trim();
  let runtimeLib = (cfg.get("runtimeLib", "") || "").trim();

  const folder = docUri
    ? vscodeApi.workspace.getWorkspaceFolder(docUri)
    : undefined;
  const root = folder ? folder.uri.fsPath : undefined;
  const cwd = path.dirname(docUri.fsPath);

  if (root) {
    if (compilerPath === "baf") {
      const localBin = path.join(root, "build", "baf");
      if (fs.existsSync(localBin)) {
        compilerPath = localBin;
      }
    }
    if (!stdDir) {
      const localStd = path.join(root, "std");
      if (fs.existsSync(localStd)) {
        stdDir = localStd;
      }
    }
    if (!runtimeLib) {
      const localRt = path.join(root, "build", "runtime", "libbaf_runtime.a");
      if (fs.existsSync(localRt)) {
        runtimeLib = localRt;
      }
    }
  }

  const env = { ...process.env };
  if (stdDir) {
    env.BAF_STD_DIR = path.resolve(root || cwd, stdDir);
  }
  if (runtimeLib) {
    env.BAF_RUNTIME_LIB = path.resolve(root || cwd, runtimeLib);
  }
  if (compilerPath.includes(path.sep)) {
    compilerPath = path.resolve(root || cwd, compilerPath);
  }

  return { compilerPath, env, cwd };
}

function quoteShellArg(arg) {
  if (/^[a-zA-Z0-9_./:-]+$/.test(arg)) {
    return arg;
  }
  return `"${arg.replace(/(["\\$`])/g, "\\$1")}"`;
}

function runInTerminal(name, compilerPath, args, env, cwd, vscodeApi) {
  const terminal = vscodeApi.window.createTerminal({
    name,
    cwd,
    env: {
      BAF_STD_DIR: env.BAF_STD_DIR || undefined,
      BAF_RUNTIME_LIB: env.BAF_RUNTIME_LIB || undefined,
    },
  });
  terminal.show(true);
  const cmdLine = [compilerPath, ...args].map(quoteShellArg).join(" ");
  terminal.sendText(cmdLine);
}

function registerSuiteFeatures(vscode) {
  const suites = [
    { command: "baf.testFile", title: "run file tests", kind: "test", fileOnly: true },
    { command: "baf.test", title: "run package tests", kind: "test", fileOnly: false },
    { command: "baf.benchFile", title: "run file benchmarks", kind: "bench", fileOnly: true },
    { command: "baf.bench", title: "run package benchmarks", kind: "bench", fileOnly: false },
  ];
  const lenses = vscode.languages.registerCodeLensProvider({ language: "baf", scheme: "file" }, {
    provideCodeLenses(document) {
      const kind = suiteKind(document.uri.fsPath);
      return suites.filter((suite) => suite.kind === kind).map(({ command, title }) =>
        new vscode.CodeLens(new vscode.Range(0, 0, 0, 0), { command, title, arguments: [document.uri] }));
    },
  });

  return [lenses, ...suites.map(({ command, kind, fileOnly }) =>
    vscode.commands.registerCommand(command, async (uri = vscode.window.activeTextEditor?.document.uri) => {
      const fileKind = uri?.scheme === "file" ? suiteKind(uri.fsPath) : undefined;
      const supportsFile = fileKind === kind || (kind === "bench" && fileKind === "test");
      if (uri?.scheme !== "file" || !uri.fsPath.endsWith(".baf") || (fileOnly && !supportsFile)) {
        vscode.window.showInformationMessage(fileOnly ? `Open a .${kind}.baf file.` : "Open a .baf file in a package.");
        return;
      }
      const { compilerPath, env, cwd } = resolveTooling(uri, vscode);
      for (const doc of vscode.workspace.textDocuments) {
        if (doc.languageId !== "baf" || doc.uri.scheme !== "file" || !doc.isDirty ||
            path.dirname(doc.uri.fsPath) !== cwd) continue;
        const docKind = suiteKind(doc.uri.fsPath);
        if (docKind && (fileOnly ? doc.uri.fsPath !== uri.fsPath : kind === "test" && docKind === "bench")) continue;
        if (!await doc.save()) return;
      }
      const args = fileOnly ? [kind, uri.fsPath] : [kind, cwd, "--no-recursive"];
      runInTerminal(kind === "test" ? "Baf Test" : "Baf Bench", compilerPath, args, env, cwd, vscode);
    })
  )];
}

function activate(context) {
  const vscode = require("vscode");
  const diagnostics = registerDiagnostics(vscode, resolveTooling);
  context.subscriptions.push(diagnostics, registerFormatting(vscode, resolveTooling),
    ...registerLanguageFeatures(vscode, resolveTooling),
    ...registerSuiteFeatures(vscode));

  context.subscriptions.push(
    vscode.commands.registerCommand("baf.check", () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "baf") {
        vscode.window.showInformationMessage("Open a .baf file to check.");
        return;
      }
      diagnostics.check(editor.document);
    }),
    vscode.commands.registerCommand("baf.run", () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "baf") {
        vscode.window.showInformationMessage("Open a .baf file to run.");
        return;
      }
      const doc = editor.document;
      const { compilerPath, env, cwd } = resolveTooling(doc.uri, vscode);
      runInTerminal("Baf Run", compilerPath, ["run", doc.uri.fsPath], env, cwd, vscode);
    })
  );
}

function deactivate() {}

module.exports = {
  activate,
  deactivate,
  parseDiagnosticLine,
  parseDiagnostics,
  registerSuiteFeatures,
  resolveTooling,
};
