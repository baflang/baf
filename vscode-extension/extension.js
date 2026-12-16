const fs = require("fs");
const path = require("path");

const { parseDiagnosticLine, parseDiagnostics, registerDiagnostics } = require("./diagnostics");
const { registerLanguageFeatures } = require("./language");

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
      const localBin = path.join(root, "build", "compiler", "baf");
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

function activate(context) {
  const vscode = require("vscode");
  const diagnostics = registerDiagnostics(vscode, resolveTooling);
  context.subscriptions.push(diagnostics, ...registerLanguageFeatures(vscode, resolveTooling));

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
    }),
    vscode.commands.registerCommand("baf.test", () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "baf") {
        vscode.window.showInformationMessage("Open a .baf file in a package to test.");
        return;
      }
      const doc = editor.document;
      const pkgDir = path.dirname(doc.uri.fsPath);
      const { compilerPath, env, cwd } = resolveTooling(doc.uri, vscode);
      runInTerminal("Baf Test", compilerPath, ["test", pkgDir], env, cwd, vscode);
    })
  );
}

function deactivate() {}

module.exports = {
  activate,
  deactivate,
  parseDiagnosticLine,
  parseDiagnostics,
};
