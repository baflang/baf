const { execFile } = require("node:child_process");

function registerFormatting(vscode, resolveTooling) {
  return vscode.languages.registerDocumentFormattingEditProvider(
    [{ language: "baf", scheme: "file" }, { language: "baf", scheme: "untitled" }],
    {
      provideDocumentFormattingEdits(document, _options, token) {
        if (token.isCancellationRequested) return [];
        const source = document.getText();
        const version = document.version;
        const { compilerPath, env, cwd } = resolveTooling(document.uri, vscode);
        return new Promise((resolve) => {
          const child = execFile(compilerPath, ["fmt", "--stdin", document.uri.fsPath], {
            env, cwd, timeout: 10000, maxBuffer: 16 * 1024 * 1024,
          }, (error, stdout) => {
            cancellation.dispose();
            if (error || token.isCancellationRequested || document.version !== version ||
                stdout === source || !stdout.endsWith("\n")) {
              resolve([]);
              return;
            }
            const range = new vscode.Range(document.positionAt(0), document.positionAt(source.length));
            resolve([vscode.TextEdit.replace(range, stdout)]);
          });
          const cancellation = token.onCancellationRequested(() => child.kill());
          // The compiler can exit early when the installed version lacks fmt.
          child.stdin.on("error", () => {});
          child.stdin.end(source);
        });
      },
    }
  );
}

module.exports = { registerFormatting };
