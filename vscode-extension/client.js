const { spawn } = require("node:child_process");

/**
 * Runs the language server, `baf lsp`, from when the first Baf file is open.
 * VS Code shows its diagnostics, formatting and code actions. Hover, completion
 * and navigation use the source index in language.js, which asks the server
 * for the types of variables and for packages to import.
 */
function createServer(vscode, resolveTooling) {
  const isBaf = (doc) => doc.languageId === "baf" && ["file", "untitled"].includes(doc.uri.scheme);
  let client;
  let ready;

  // The client starts the server again with this if it ends by itself.
  async function run(uri) {
    const { compilerPath, env, cwd } = resolveTooling(uri, vscode);
    const child = spawn(compilerPath, ["lsp"], { env, cwd });
    await new Promise((resolve, reject) => {
      child.once("spawn", resolve);
      child.once("error", reject);
    });
    return child;
  }

  function start(doc) {
    if (ready || !isBaf(doc)) return;
    // This module needs the one of VS Code, which tests do not have.
    const { LanguageClient } = require("vscode-languageclient/node");
    const config = vscode.workspace.getConfiguration("baf", doc.uri);
    client = new LanguageClient("baf", "Baf Language Server", () => run(doc.uri), {
      documentSelector: [{ language: "baf", scheme: "file" }, { language: "baf", scheme: "untitled" }],
      synchronize: { configurationSection: "baf" },
      initializationOptions: {
        checkOnSave: config.get("checkOnSave", true),
        checkOnChange: config.get("checkOnChange", true),
      },
      // language.js shows the server's types together with documentation.
      middleware: { provideHover: () => undefined },
    });
    ready = client.start().then(() => true, (error) => {
      vscode.window.showErrorMessage(
        `The Baf language server did not start: ${error.message}. It needs a compiler that has 'baf lsp'; ` +
        "update Baf or set baf.compilerPath.");
      return false;
    });
  }

  async function request(method, params, fallback) {
    try {
      return ready && await ready && client.isRunning() ? await client.sendRequest(method, params) : fallback;
    } catch {
      return fallback;
    }
  }

  const textDocument = (doc) => ({ uri: client.code2ProtocolConverter.asUri(doc.uri) });
  const subscriptions = [
    vscode.workspace.onDidOpenTextDocument(start),
    vscode.workspace.onDidChangeConfiguration((event) => {
      const changed = ["compilerPath", "stdDir", "runtimeLib"].some((name) => event.affectsConfiguration(`baf.${name}`));
      if (changed && client) client.restart().catch(() => {});
    }),
  ];
  vscode.workspace.textDocuments.forEach(start);

  return {
    // Returns the types that the compiler gives to the names in source, by byte offsets.
    async hovers(doc, source) {
      return ready ? request("baf/hovers", { textDocument: textDocument(doc), text: source }, []) : [];
    },
    // Returns the packages called name that doc could import, or all, and the edits that import them.
    async imports(doc, name = "") {
      return ready ? request("baf/imports", { textDocument: textDocument(doc), name }, []) : [];
    },
    async check(doc) {
      start(doc);
      if (await ready && client.isRunning()) await client.sendNotification("baf/check", { textDocument: textDocument(doc) });
    },
    dispose() {
      for (const subscription of subscriptions) subscription.dispose();
      return client?.dispose();
    },
  };
}

module.exports = { createServer };
