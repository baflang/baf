const { execFile } = require("node:child_process");
const fs = require("node:fs/promises");
const path = require("node:path");
const { BUILTINS, indexSource, isName, tokenize, visibleSymbols } = require("./symbols");

const TYPES = new Set(["Struct", "Interface"]);
const TEST_SUFFIX = ".test.baf";
function isTest(file) {
  const name = path.basename(file);
  return name.length > TEST_SUFFIX.length && name.endsWith(TEST_SUFFIX);
}

function registerLanguageFeatures(vscode, resolveTooling) {
  const openIndexes = new WeakMap();
  const diskIndexes = new Map();
  const pendingHovers = new WeakMap();

  function openIndex(document) {
    let index = openIndexes.get(document);
    if (index?.version !== document.version) {
      index = indexSource(document.getText());
      index.version = document.version;
      index.file = document.uri.fsPath;
      openIndexes.set(document, index);
    }
    return index;
  }

  async function diskIndex(file) {
    try {
      const stat = await fs.stat(file);
      const stamp = `${stat.mtimeMs}:${stat.ctimeMs}:${stat.size}`;
      const previous = diskIndexes.get(file);
      if (previous?.stamp === stamp) return previous;
      const index = indexSource(await fs.readFile(file, "utf8"));
      index.file = file;
      index.stamp = stamp;
      if (diskIndexes.size >= 256) diskIndexes.delete(diskIndexes.keys().next().value);
      diskIndexes.set(file, index);
      return index;
    } catch (error) {
      if (["ENOENT", "ENOTDIR", "EACCES", "EPERM"].includes(error.code)) return undefined;
      throw error;
    }
  }

  function request(document) {
    const root = openIndex(document);
    const tooling = resolveTooling(document.uri, vscode);
    const open = new Map([[root.file, root]]);
    const directories = new Map();
    const namespaces = new Map();
    const importDirectories = new Map();

    for (const doc of vscode.workspace.textDocuments) {
      if (doc !== document && doc.languageId === "baf" && doc.uri.scheme === "file") {
        open.set(doc.uri.fsPath, doc);
      }
    }

    function loadDirectory(dir) {
      if (!directories.has(dir)) {
        directories.set(dir, (async () => {
          const entries = await fs.readdir(dir).catch(() => []);
          const names = new Set(entries.filter((name) => name.endsWith(".baf")).map((name) => path.join(dir, name)));
          for (const file of open.keys()) {
            if (path.dirname(file) === dir) names.add(file);
          }
          const indexes = await Promise.all(Array.from(names, (file) => {
            const doc = open.get(file);
            return doc === root ? root : doc ? openIndex(doc) : diskIndex(file);
          }));
          return indexes.filter(Boolean);
        })());
      }
      return directories.get(dir);
    }

    function importDirectory({ target }) {
      if (!importDirectories.has(target)) {
        const { compilerPath, env, cwd } = tooling;
        importDirectories.set(target, new Promise((resolve) => {
          execFile(compilerPath, ["resolve-import", target], { env, cwd, timeout: 3000 }, (error, stdout) => {
            resolve(error ? undefined : stdout.replace(/\r?\n$/, ""));
          });
        }));
      }
      return importDirectories.get(target);
    }

    async function importPackage(symbol) {
      const dir = await importDirectory(symbol);
      return dir ? (await loadDirectory(dir)).filter((file) => !isTest(file.file)) : [];
    }

    function imports(index) {
      if (!namespaces.has(index)) {
        namespaces.set(index, Promise.all(index.imports.map(async (symbol) => {
          if (symbol.explicit) return symbol;
          const dir = await importDirectory(symbol);
          if (!dir) return symbol;
          return { ...symbol, name: path.basename(dir) };
        })));
      }
      return namespaces.get(index);
    }

    async function packageFiles(index) {
      const files = await loadDirectory(path.dirname(index.file));
      const siblings = files.filter((file) => file !== index && (isTest(index.file) || !isTest(file.file)));
      const hasMain = (file) => file.symbols.some((symbol) => symbol.name === "main" &&
        symbol.kind === "Function" && symbol.scopeStart === undefined);
      if ([index, ...siblings].filter(hasMain).length > 1) return [index];
      return [index, ...siblings];
    }

    async function visible(index, offset) {
      const result = new Map(BUILTINS.map((symbol) => [symbol.name, symbol]));
      const files = await packageFiles(index);
      for (const file of files.slice(1)) {
        for (const symbol of file.symbols) {
          if (symbol.scopeStart === undefined) result.set(symbol.name, symbol);
        }
      }
      for (const symbol of await imports(index)) result.set(symbol.name, symbol);
      for (const [name, symbol] of visibleSymbols(index, offset)) result.set(name, symbol);
      return result;
    }

    async function membersOf(expression, from, depth) {
      const symbol = expression?.symbol;
      if (symbol?.kind === "Module") {
        const files = await importPackage(symbol);
        return files.flatMap((file) => file.symbols.filter((item) => item.public));
      }
      const type = expression?.type ?? await typeOf(symbol, depth);
      if (!type) return [];
      const match = /^\s*\*?\s*([a-zA-Z_]\w*)(?:\s*\.\s*([a-zA-Z_]\w*))?\s*(?:<|$)/.exec(type.text);
      if (!match) return [];
      const [, first, qualified] = match;
      if (!qualified && first === "error") {
        return [{ name: "error", kind: "Method", signature: "error() str", type: "str", index: type.index }];
      }
      const owner = qualified && (await imports(type.index)).find((item) => item.name === first);
      if (qualified && !owner) return [];
      const files = owner ? await importPackage(owner) : await packageFiles(type.index);
      return files.flatMap((file) => (file.members.get(qualified || first) || []).filter(
        (item) => item.public || path.dirname(file.file) === path.dirname(from.file)
      ));
    }

    async function typeOf(symbol, depth) {
      if (!symbol || depth > 24 || !["Variable", "Constant", "Field"].includes(symbol.kind)) return undefined;
      if (symbol.type) return { text: symbol.type, index: symbol.index };
      if (!symbol.initializer) return undefined;
      const { tokens } = tokenize(symbol.initializer);
      const handler = tokens.findIndex((token) => token.value === "catch" && !token.scope);
      if (handler !== -1) tokens.length = handler;
      const context = await visible(symbol.index, symbol.offset);
      const expr = await expressionAt(tokens, tokens.length - 1, symbol.index, context, depth + 1);
      return expr?.type ?? await typeOf(expr?.symbol, depth + 1);
    }

    function skipTypeArguments(tokens, i) {
      if (tokens[i]?.value !== ">") return i;
      let depth = 1;
      while (--i >= 0) {
        if (tokens[i].value === ">") depth++;
        if (tokens[i].value === "<" && --depth === 0) return i - 1;
        if ([";", "{", "}"].includes(tokens[i].value)) break;
      }
      return -1;
    }

    async function expressionAt(tokens, i, index, context, depth = 0) {
      if (i < 0 || depth > 24) return undefined;
      const token = tokens[i];
      if (token.value === ")" && token.pair !== undefined) {
        const calleeIndex = skipTypeArguments(tokens, token.pair - 1);
        if (tokens[calleeIndex]?.value === "new") {
          return { type: { text: tokens.slice(token.pair + 1, i).map((part) => part.value).join(""), index } };
        }
        const callee = await expressionAt(tokens, calleeIndex, index, context, depth + 1);
        if (["Function", "Method"].includes(callee?.symbol?.kind)) {
          return { type: { text: callee.symbol.type || "", index: callee.symbol.index } };
        }
        return undefined;
      }
      if (token.value === "}" && token.pair !== undefined) {
        const nameIndex = skipTypeArguments(tokens, token.pair - 1);
        const constructor = await expressionAt(tokens, nameIndex, index, context, depth + 1);
        if (TYPES.has(constructor?.symbol?.kind)) {
          const start = tokens[nameIndex - 1]?.value === "." ? nameIndex - 2 : nameIndex;
          return { type: { text: tokens.slice(start, token.pair).map((part) => part.value).join(""), index } };
        }
        return undefined;
      }
      if (tokens[i - 1]?.value === "." && !tokens[i - 1].newline) {
        const base = await expressionAt(tokens, i - 2, index, context, depth + 1);
        const candidates = await membersOf(base, index, depth + 1);
        return { symbol: candidates.find((item) => item.name === token.value) };
      }
      return { symbol: context.get(token.value) };
    }

    return { root, tooling, visible, expressionAt, membersOf };
  }

  function compilerHovers(document, { root, tooling }) {
    const overlays = { [root.file]: root.source };
    for (const open of vscode.workspace.textDocuments) {
      if (open !== document && open.isDirty && open.languageId === "baf" && open.uri.scheme === "file") {
        overlays[open.uri.fsPath] = open.getText();
      }
    }
    const input = JSON.stringify(overlays);
    const pending = pendingHovers.get(document);
    if (pending?.input === input) return pending.result;

    const result = new Promise((resolve) => {
      const { compilerPath, env, cwd } = tooling;
      const args = ["check", root.file, "--overlay", "--hover-info"];
      const child = execFile(compilerPath, args, { env, cwd, timeout: 20000 }, (error, stdout) => {
        try {
          resolve(error ? [] : JSON.parse(stdout));
        } catch {
          resolve([]);
        }
      });
      child.stdin.on("error", () => {});
      child.stdin.end(input);
    });
    pendingHovers.set(document, { input, result });
    result.then(() => {
      if (pendingHovers.get(document)?.result === result) pendingHovers.delete(document);
    });
    return result;
  }

  function tokenBefore(tokens, offset) {
    let low = 0;
    let high = tokens.length;
    while (low < high) {
      const middle = (low + high) >>> 1;
      if (tokens[middle].start < offset) low = middle + 1;
      else high = middle;
    }
    return low - 1;
  }

  function markdown(symbol, signature = symbol.signature) {
    const contents = new vscode.MarkdownString();
    contents.appendCodeblock(signature, "baf");
    if (symbol.doc) contents.appendText(symbol.doc);
    return contents;
  }

  const selector = { language: "baf", scheme: "file" };
  return [
    vscode.languages.registerHoverProvider(selector, {
      async provideHover(document, position, cancellation) {
        const query = request(document);
        const { root } = query;
        const { tokens } = root;
        const offset = document.offsetAt(position);
        const previous = tokenBefore(tokens, offset);
        const i = tokens[previous + 1]?.start === offset ? previous + 1 : previous;
        const token = tokens[i];
        const arrow = token?.value === "=>";
        if (!token || token.end < offset || (!arrow && !/^[a-zA-Z_]\w*$/.test(token.value)) ||
            cancellation.isCancellationRequested) return undefined;
        const range = new vscode.Range(document.positionAt(token.start), document.positionAt(token.end));
        if ((arrow || isName(token)) && tokens.some(({ value }) => value === "=>")) {
          const hovers = await compilerHovers(document, query);
          if (cancellation.isCancellationRequested || document.version !== root.version) return undefined;
          const start = Buffer.byteLength(root.source.slice(0, token.start));
          const end = start + Buffer.byteLength(token.value);
          const hover = hovers.find((item) => item.start === start && item.end === end);
          if (hover) {
            const contents = new vscode.MarkdownString();
            for (const signature of hover.signatures) contents.appendCodeblock(signature, "baf");
            return new vscode.Hover(contents, range);
          }
        }
        if (arrow) return undefined;
        let symbol = root.declarations.get(token.start);
        if (!symbol) {
          const context = await query.visible(root, offset);
          symbol = (await query.expressionAt(tokens, i, root, context))?.symbol;
        }
        if (!symbol || cancellation.isCancellationRequested || document.version !== root.version) return undefined;
        return new vscode.Hover(markdown(symbol, symbol.definition), range);
      },
    }),
    vscode.languages.registerCompletionItemProvider(selector, {
      async provideCompletionItems(document, position, cancellation) {
        const query = request(document);
        const { root } = query;
        const { tokens, ignored } = root;
        const offset = document.offsetAt(position);
        if (ignored.some(({ start, end, closed }) => start < offset &&
            (offset < end || (offset === end && !closed)))) return undefined;
        const previous = tokenBefore(tokens, offset);
        const token = tokens[previous];
        const word = isName(token) && offset <= token.end ? token
          : isName(tokens[previous + 1]) && tokens[previous + 1].start === offset ? tokens[previous + 1] : undefined;
        const dotIndex = word && token === word ? previous - 1 : previous;
        const dot = tokens[dotIndex];
        const member = dot?.value === "." && !root.source.slice(dot.end, offset).includes("\n");
        const context = await query.visible(root, offset);
        const candidates = member
          ? await query.membersOf(await query.expressionAt(tokens, dotIndex - 1, root, context), root, 0)
          : context.values();
        if (cancellation.isCancellationRequested || document.version !== root.version) return undefined;
        const seen = new Set();
        const items = [];
        for (const symbol of candidates) {
          if (seen.has(symbol.name)) continue;
          seen.add(symbol.name);
          const item = new vscode.CompletionItem(symbol.name, vscode.CompletionItemKind[symbol.kind]);
          item.detail = symbol.signature.replace(/\s+/g, " ");
          if (symbol.doc) item.documentation = markdown(symbol);
          if (word) {
            const start = document.positionAt(word.start);
            item.range = {
              inserting: new vscode.Range(start, position),
              replacing: new vscode.Range(start, document.positionAt(word.end)),
            };
          }
          items.push(item);
        }
        return items;
      },
    }, "."),
  ];
}

module.exports = { registerLanguageFeatures };
