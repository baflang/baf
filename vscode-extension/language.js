const { execFile } = require("node:child_process");
const fs = require("node:fs/promises");
const path = require("node:path");
const { BUILTINS, indexSource, isName, tokenize, typeEnd, visibleSymbols } = require("./symbols");

const TYPES = new Set(["Struct", "Interface"]);
const TYPE_SYMBOLS = new Set([...TYPES, "TypeParameter", "Module"]);
function suiteKind(file) {
  return /^.+\.(test|bench)\.baf$/.exec(path.basename(file))?.[1];
}

function sameSymbol(a, b) {
  return Boolean(a?.index && b?.index && a.index.file === b.index.file && a.offset === b.offset);
}

// Target-specific files may declare the same API for different platforms.
function targetOf(file) {
  return /\.(linux|darwin|windows)(?:_(x86_64|aarch64))?(?:\.(?:test|bench))?\.baf$/.exec(file);
}

function matchesTarget(file, from) {
  const target = targetOf(file);
  if (!target) return true;
  const preferred = targetOf(from);
  const os = preferred?.[1] ?? process.platform.replace("win32", "windows");
  const arch = preferred?.[2] ?? ({ x64: "x86_64", arm64: "aarch64" })[process.arch];
  return target[1] === os && (!target[2] || target[2] === arch);
}

function sameRenameSymbol(a, b) {
  if (sameSymbol(a, b)) return true;
  if (!a?.index || !b?.index || a.scopeStart !== undefined || b.scopeStart !== undefined ||
      a.kind === "Module" || a.kind !== b.kind || a.name !== b.name || a.owner !== b.owner) return false;
  const aTarget = targetOf(a.index.file);
  const bTarget = targetOf(b.index.file);
  // Alternate implementations of one declaration in platform-specific
  // versions of the same source file must keep their shared name.
  return Boolean(aTarget && bTarget && aTarget[0] !== bTarget[0] &&
    a.index.file.slice(0, aTarget.index) === b.index.file.slice(0, bTarget.index) &&
    suiteKind(a.index.file) === suiteKind(b.index.file));
}

function registerLanguageFeatures(vscode, resolveTooling, server) {
  const openIndexes = new WeakMap();
  const diskIndexes = new Map();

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
      if (!stat.isFile()) return undefined;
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

  function request(document, { useCompilerTypes = false, incompleteDot } = {}) {
    const root = openIndex(document);
    const tooling = resolveTooling(document.uri, vscode);
    const open = new Map([[root.file, root]]);
    const directories = new Map();
    const namespaces = new Map();
    const importDirectories = new Map();
    const packageContexts = new Map();
    let hoverResult;

    async function hoverAt(start, end) {
      const hovers = await (hoverResult ??= compilerHovers(document, root, incompleteDot));
      const byteStart = Buffer.byteLength(root.source.slice(0, start));
      const byteEnd = byteStart + Buffer.byteLength(root.source.slice(start, end));
      return hovers.find((item) => item.start === byteStart && item.end === byteEnd);
    }

    for (const doc of vscode.workspace.textDocuments) {
      if (doc !== document && doc.languageId === "baf" && doc.uri.scheme === "file") {
        open.set(doc.uri.fsPath, openIndex(doc));
      }
    }

    function loadFile(file) {
      return open.get(file) ?? diskIndex(file);
    }

    function loadDirectory(dir) {
      if (!directories.has(dir)) {
        directories.set(dir, (async () => {
          const entries = await fs.readdir(dir).catch(() => []);
          const names = new Set(entries.filter((name) => name.endsWith(".baf")).map((name) => path.join(dir, name)));
          for (const file of open.keys()) {
            if (path.dirname(file) === dir) names.add(file);
          }
          const indexes = await Promise.all(Array.from(names).sort().map(loadFile));
          return indexes.filter(Boolean);
        })());
      }
      return directories.get(dir);
    }

    function importDirectory({ target, index }) {
      const dir = path.dirname(index.file);
      const key = JSON.stringify([dir, target]);
      if (!importDirectories.has(key)) {
        const { compilerPath, env } = vscode.workspace.getWorkspaceFolder(vscode.Uri.file(index.file))
          ? resolveTooling(vscode.Uri.file(index.file), vscode) : tooling;
        importDirectories.set(key, new Promise((resolve) => {
          execFile(compilerPath, ["resolve-import", target], { env, cwd: dir, timeout: 3000 }, (error, stdout) => {
            const resolved = stdout.replace(/\r?\n$/, "");
            resolve(error || !resolved ? undefined : path.resolve(dir, resolved));
          });
        }));
      }
      return importDirectories.get(key);
    }

    async function packageIn(dir, from) {
      return (await loadDirectory(dir)).filter((file) => !suiteKind(file.file) && matchesTarget(file.file, from));
    }

    async function importPackage(symbol) {
      const dir = await importDirectory(symbol);
      return dir ? packageIn(dir, symbol.index.file) : [];
    }

    const publicSymbols = (files) => files.flatMap((file) =>
      file.symbols.filter((item) => item.public && item.scopeStart === undefined));

    // Returns the public symbols of the package in a directory.
    async function exported(dir) {
      return publicSymbols(await packageIn(dir, root.file));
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
      const kind = suiteKind(index.file);
      const siblings = files.filter((file) => {
        const siblingKind = suiteKind(file.file);
        return file.file !== index.file && (!siblingKind || kind === siblingKind || kind === "bench") &&
          matchesTarget(file.file, index.file);
      });
      const hasMain = (file) => file.symbols.some((symbol) => symbol.name === "main" &&
        symbol.kind === "Function" && symbol.scopeStart === undefined);
      if ([index, ...siblings].filter(hasMain).length > 1) return [index];
      return [index, ...siblings];
    }

    function packageContext(index) {
      if (!packageContexts.has(index)) {
        packageContexts.set(index, (async () => {
          const result = new Map(BUILTINS.map((symbol) => [symbol.name, symbol]));
          const files = await packageFiles(index);
          for (const file of files.slice(1)) {
            for (const symbol of file.symbols) {
              if (symbol.scopeStart === undefined) result.set(symbol.name, symbol);
            }
          }
          for (const symbol of await imports(index)) result.set(symbol.name, symbol);
          return result;
        })());
      }
      return packageContexts.get(index);
    }

    async function visible(index, offset, typesOnly = false) {
      const filter = (symbol) => !typesOnly || TYPE_SYMBOLS.has(symbol.kind);
      const result = new Map([...await packageContext(index)].filter(([, symbol]) => filter(symbol)));
      for (const [name, symbol] of visibleSymbols(index, offset, filter)) result.set(name, symbol);
      return result;
    }

    async function membersOf(expression, from, depth) {
      const symbol = expression?.symbol;
      if (symbol?.kind === "Module") {
        return publicSymbols(await importPackage(symbol));
      }
      const type = expression?.type ?? (TYPES.has(symbol?.kind) ? { text: symbol.name, index: symbol.index }
        : await typeOf(symbol, depth));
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
      if (useCompilerTypes && symbol.index === root) {
        const hover = await hoverAt(symbol.offset, symbol.end);
        const prefix = `${symbol.name} `;
        if (hover?.signatures.length === 1 && hover.signatures[0].startsWith(prefix)) {
          return { text: hover.signatures[0].slice(prefix.length), index: root };
        }
      }
      if (!symbol.initializer) return undefined;
      const { tokens } = tokenize(symbol.initializer);
      const handler = tokens.findIndex((token) => token.value === "catch" && !token.scope);
      if (handler !== -1) tokens.length = handler;
      const context = await visible(symbol.index, symbol.offset);
      const expr = await expressionAt(tokens, tokens.length - 1, symbol.index, context, depth + 1);
      const type = expr?.type ?? await typeOf(expr?.symbol, depth + 1);
      if (!type) return undefined;
      if (symbol.rangePosition !== undefined) {
        const map = /^\s*map\s*\[([^\]]+)\]\s*(.+)$/.exec(type.text);
        const sequence = /^\s*\[[^\]]*\]\s*(.+)$/.exec(type.text);
        const text = map ? map[symbol.rangePosition + 1] : sequence ? (symbol.rangePosition === 0 ? "i64" : sequence[1])
          : type.text === "str" ? (symbol.rangePosition === 0 ? "i64" : "u8") : undefined;
        return text ? { ...type, text } : undefined;
      }
      if (type.text.trim().startsWith("(") && (symbol.tuplePosition !== undefined ||
          tokens[0]?.value === "try" || handler !== -1)) {
        const parts = tokenize(type.text).tokens;
        const position = symbol.tuplePosition ?? 0;
        let start = 1;
        for (let item = 0; start < parts.length; item++) {
          const end = typeEnd(parts, start);
          if (end === start) break;
          if (item === position) return { ...type, text: type.text.slice(parts[start].start, parts[end - 1].end) };
          if (parts[end]?.value !== ",") break;
          start = end + 1;
        }
        return undefined;
      }
      if (symbol.tuplePosition > 0) return undefined;
      return type;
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

    function compositeType(tokens, brace) {
      const name = skipTypeArguments(tokens, brace - 1);
      if (!isName(tokens[name])) return undefined;
      let start = tokens[name - 1]?.value === "." ? name - 2 : name;
      // Include slice, array, map, and pointer prefixes when present.
      while (start > 0) {
        const previous = tokens[start - 1];
        if (previous.value === "*") {
          start--;
        } else if (previous.value === "]" && previous.pair !== undefined) {
          start = previous.pair;
          if (tokens[start - 1]?.value === "map") start--;
        } else {
          break;
        }
      }
      return typeEnd(tokens, start) === brace ? { start, name } : undefined;
    }

    async function expressionAt(tokens, i, index, context, depth = 0) {
      if (i < 0 || depth > 24) return undefined;
      const token = tokens[i];
      if (token.value === ")" && token.pair !== undefined) {
        const calleeIndex = skipTypeArguments(tokens, token.pair - 1);
        if (["new", "make"].includes(tokens[calleeIndex]?.value)) {
          const start = token.pair + 1;
          const end = typeEnd(tokens, start);
          return { type: { text: tokens.slice(start, end).map((part) => part.value).join(""), index } };
        }
        const callee = await expressionAt(tokens, calleeIndex, index, context, depth + 1);
        if (["Function", "Method"].includes(callee?.symbol?.kind)) {
          return { type: { text: callee.symbol.type || "", index: callee.symbol.index } };
        }
        if (TYPES.has(callee?.symbol?.kind)) return { type: { text: callee.symbol.name, index: callee.symbol.index } };
        // Parenthesized values such as (*p).field.
        if (!isName(tokens[calleeIndex]) && ![")", "]", "}"].includes(tokens[calleeIndex]?.value)) {
          return expressionAt(tokens, i - 1, index, context, depth + 1);
        }
        return undefined;
      }
      if (token.value === "]" && token.pair !== undefined) {
        const base = await expressionAt(tokens, token.pair - 1, index, context, depth + 1);
        const type = base?.type ?? await typeOf(base?.symbol, depth + 1);
        const element = /^\s*(?:map\s*)?\[[^\]]*\]\s*(.+)$/.exec(type?.text || "");
        if (element) {
          const sliced = tokens.slice(token.pair + 1, i).some((part) => part.container === token.pair && part.value === ":");
          return { type: { text: sliced ? "[]" + element[1] : element[1], index: type.index } };
        }
        return undefined;
      }
      if (token.value === "}" && token.pair !== undefined) {
        const literal = compositeType(tokens, token.pair);
        if (literal) {
          const constructor = await expressionAt(tokens, literal.name, index, context, depth + 1);
          if (TYPES.has(constructor?.symbol?.kind) || ["[", "map"].includes(tokens[literal.start].value)) {
            return { type: { text: tokens.slice(literal.start, token.pair).map((part) => part.value).join(""), index } };
          }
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

    async function resolve(index, i) {
      const token = index.tokens[i];
      if (!token) return undefined;
      const imported = index.importTokens.get(token.start);
      if (imported) return (await imports(index)).find((symbol) => sameSymbol(symbol, imported));
      const declaration = index.declarations.get(token.start);
      if (declaration) return declaration;
      if (!isName(token) || token.value === "_") return undefined;
      const context = await visible(index, token.start, index.typeReferences.has(token.start));
      // Named struct literal fields (including attribute arguments) use the
      // struct's member namespace rather than the surrounding local scope.
      if (index.tokens[i + 1]?.value === ":" && ["{", ","].includes(index.tokens[i - 1]?.value)) {
        const brace = index.tokens[token.container];
        if (brace?.value === "{" && !index.switchCases.has(brace)) {
          const literal = compositeType(index.tokens, token.container);
          if (literal && !["[", "map", "*"].includes(index.tokens[literal.start].value)) {
            const constructor = await expressionAt(index.tokens, literal.name, index, await visible(index, token.start, true));
            if (!TYPES.has(constructor?.symbol?.kind)) return undefined;
            const members = await membersOf(constructor, index, 0);
            return members.find((symbol) => symbol.kind === "Field" && symbol.name === token.value);
          }
        }
      }
      return (await expressionAt(index.tokens, i, index, context))?.symbol;
    }

    return { root, tooling, visible, expressionAt, membersOf, resolve, imports, importPackage, loadDirectory, loadFile, open,
      hoverAt, typeOf, exported };
  }

  function compilerHovers(document, root, incompleteDot) {
    // A dangling selector is a parse error. Typecheck its receiver
    // instead, preserving every source offset for the hover lookup.
    const source = incompleteDot === undefined ? root.source :
      root.source.slice(0, incompleteDot) + " " + root.source.slice(incompleteDot + 1);
    return server.hovers(document, source);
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

  function tokenAt(document, index, position) {
    const offset = document.offsetAt(position);
    const previous = tokenBefore(index.tokens, offset);
    const i = index.tokens[previous + 1]?.start === offset ? previous + 1 : previous;
    return index.tokens[i]?.end >= offset ? i : -1;
  }

  function sourcePosition(index, offset) {
    const lines = index.source.slice(0, offset).split("\n");
    return new vscode.Position(lines.length - 1, lines.at(-1).length);
  }

  function sourceRange(index, start, end) {
    return new vscode.Range(sourcePosition(index, start), sourcePosition(index, end));
  }

  function markdown(symbol, signature = symbol.signature, packageDocs = []) {
    const contents = new vscode.MarkdownString();
    contents.appendCodeblock(signature, "baf");
    if (symbol.doc) contents.appendText(symbol.doc);
    for (const doc of packageDocs) contents.appendMarkdown("\n\n" + doc);
    return contents;
  }

  function stale(document, query, cancellation) {
    return cancellation.isCancellationRequested || document.version !== query.root.version;
  }

  async function renameTarget(document, position, cancellation) {
    const query = request(document);
    const i = tokenAt(document, query.root, position);
    const token = query.root.tokens[i];
    if (!isName(token) || token.value === "_") return undefined;
    const symbol = await query.resolve(query.root, i);
    if (!symbol?.index || stale(document, query, cancellation)) return undefined;
    if (path.dirname(symbol.index.file) !== path.dirname(query.root.file) &&
        !vscode.workspace.getWorkspaceFolder(vscode.Uri.file(symbol.index.file))) {
      throw new Error("The declaration is outside the open workspace.");
    }
    return { query, token, symbol };
  }

  async function renameFiles(query, symbol, cancellation) {
    const declaration = symbol.index;
    if (symbol.scopeStart !== undefined || symbol.kind === "Module") return [declaration];

    const files = new Map((await query.loadDirectory(path.dirname(declaration.file))).map((index) => [index.file, index]));
    files.set(declaration.file, declaration);
    if (symbol.public) {
      const uris = await vscode.workspace.findFiles("**/*.baf", undefined, undefined, cancellation);
      const paths = new Set([...uris.filter((uri) => uri.scheme === "file").map((uri) => uri.fsPath), ...query.open.keys()]);
      for (const file of paths) {
        if (cancellation.isCancellationRequested) break;
        if (!files.has(file)) {
          const index = await query.loadFile(file);
          if (index?.tokens.some((token) => token.value === symbol.name)) files.set(file, index);
        }
      }
    }
    return [...files.values()];
  }

  async function conflictingDeclaration(query, symbol, name, files) {
    const dir = path.dirname(symbol.index.file);
    for (const file of files) {
      if (path.dirname(file.file) !== dir) continue;
      for (const candidate of new Set([...file.declarations.values(), ...await query.imports(file)])) {
        if (candidate.name !== name || sameSymbol(candidate, symbol)) continue;
        if (symbol.kind === "Module" || candidate.kind === "Module") {
          if (file.file === symbol.index.file && !symbol.owner && !candidate.owner &&
              symbol.scopeStart === undefined && candidate.scopeStart === undefined) return true;
        } else if (symbol.owner || candidate.owner) {
          if (symbol.owner && symbol.owner === candidate.owner) return true;
        } else if (symbol.scopeStart !== undefined || candidate.scopeStart !== undefined) {
          if (file.file === symbol.index.file && symbol.scopeId === candidate.scopeId) return true;
        } else {
          return true;
        }
      }
    }
    return false;
  }

  async function checkCapture(query, symbol, file, i, newName) {
    if (symbol.owner || file.tokens[i - 1]?.value === "." || file.declarations.has(file.tokens[i].start)) return;
    const token = file.tokens[i];
    const conflict = (await query.visible(file, token.start, file.typeReferences.has(token.start))).get(newName);
    if (conflict && !sameSymbol(conflict, symbol)) {
      throw new Error(`'${newName}' is already visible at a reference to '${symbol.name}'.`);
    }
  }

  async function checkLocalCapture(query, symbol, file, i) {
    // A new local name can also capture a reference that previously referred
    // to an outer binding, including a package alias.
    const token = file.tokens[i];
    const scopeStart = symbol.kind === "Module" ? 0 : symbol.scopeStart;
    const scopeEnd = symbol.kind === "Module" ? file.source.length : symbol.scopeEnd;
    if (scopeStart === undefined || token.start < scopeStart || token.start >= scopeEnd ||
        file.tokens[i - 1]?.value === "." || file.declarations.has(token.start)) return;
    if (symbol.kind !== "Module" && file.typeReferences.has(token.start) !== TYPE_SYMBOLS.has(symbol.kind)) return;
    const other = await query.resolve(file, i);
    if (other && !other.owner && (other.scopeStart === undefined || other.scopeStart < scopeStart)) {
      throw new Error(`Renaming '${symbol.name}' would change a reference to '${token.value}'.`);
    }
  }

  const selector = { language: "baf", scheme: "file" };
  return [
    vscode.languages.registerHoverProvider(selector, {
      async provideHover(document, position, cancellation) {
        const query = request(document, { useCompilerTypes: true });
        const { root } = query;
        const { tokens } = root;
        let i = tokenAt(document, root, position);
        // The editor can report the caret at the end of a one-letter name,
        // which is also the start of adjacent punctuation such as `,` or `.`.
        if (i > 0 && tokens[i].start === document.offsetAt(position) && tokens[i - 1].end === tokens[i].start &&
            isName(tokens[i - 1]) && !isName(tokens[i]) && tokens[i].value !== "=>") i--;
        const token = tokens[i];
        const arrow = token?.value === "=>";
        if (!token || (!arrow && !/^[a-zA-Z_]\w*$/.test(token.value) && !root.importTokens.has(token.start)) ||
            cancellation.isCancellationRequested) return undefined;
        const range = new vscode.Range(document.positionAt(token.start), document.positionAt(token.end));
        if (arrow || isName(token)) {
          const hover = await query.hoverAt(token.start, token.end);
          if (stale(document, query, cancellation)) return undefined;
          if (hover) {
            const contents = new vscode.MarkdownString();
            for (const signature of hover.signatures) contents.appendCodeblock(signature, "baf");
            const symbol = root.declarations.get(token.start) ?? visibleSymbols(root, token.start).get(token.value);
            if (symbol?.doc && ["Variable", "Constant"].includes(symbol.kind)) contents.appendText(symbol.doc);
            return new vscode.Hover(contents, range);
          }
        }
        if (arrow) return undefined;
        const symbol = await query.resolve(root, i);
        // Keep keyword hover information from the existing builtin index.
        const item = symbol ?? BUILTINS.find(({ name }) => name === token.value);
        if (!item) return undefined;
        const files = item.kind === "Module" ? await query.importPackage(item) : [];
        const docs = [...new Set(files.map((file) => file.packageDoc).filter(Boolean))];
        let signature = item.definition;
        if (["Variable", "Constant"].includes(item.kind) && item.scopeStart !== undefined && !item.type) {
          const type = await query.typeOf(item, 0);
          if (type) signature = `${item.name} ${type.text}`;
        }
        if (stale(document, query, cancellation)) return undefined;
        return new vscode.Hover(markdown(item, signature, docs), range);
      },
    }),
    vscode.languages.registerDefinitionProvider(selector, {
      async provideDefinition(document, position, cancellation) {
        const query = request(document);
        const i = tokenAt(document, query.root, position);
        const symbol = await query.resolve(query.root, i);
        if (!symbol?.index || stale(document, query, cancellation)) return undefined;
        if (symbol.kind === "Module") {
          const files = await query.importPackage(symbol);
          const file = files.find((index) => index.packageDoc) ?? files[0];
          if (!file || stale(document, query, cancellation)) return undefined;
          return new vscode.Location(vscode.Uri.file(file.file), sourceRange(file, 0, 0));
        }
        return new vscode.Location(vscode.Uri.file(symbol.index.file),
          sourceRange(symbol.index, symbol.offset, symbol.end));
      },
    }),
    vscode.languages.registerRenameProvider(selector, {
      async prepareRename(document, position, cancellation) {
        const target = await renameTarget(document, position, cancellation);
        if (!target) return undefined;
        const { token, symbol } = target;
        return { range: sourceRange(target.query.root, token.start, token.end), placeholder: symbol.name };
      },
      async provideRenameEdits(document, position, newName, cancellation) {
        if (!isName({ value: newName }) || newName === "_") {
          throw new Error("Enter a valid Baf identifier.");
        }
        const target = await renameTarget(document, position, cancellation);
        if (!target) return undefined;
        const { query, symbol } = target;
        const edit = new vscode.WorkspaceEdit();
        if (symbol.name === newName) return edit;
        if (TYPES.has(symbol.kind) && BUILTINS.some((item) => item.kind === "TypeParameter" && item.name === newName)) {
          throw new Error(`'${newName}' is a builtin type name.`);
        }
        const files = await renameFiles(query, symbol, cancellation);
        if (stale(document, query, cancellation)) return undefined;
        if (await conflictingDeclaration(query, symbol, newName, files)) {
          throw new Error(`A declaration named '${newName}' already exists in this scope.`);
        }
        for (const file of files) {
          for (const [i, token] of file.tokens.entries()) {
            if (stale(document, query, cancellation)) return undefined;
            if (token.value === newName) await checkLocalCapture(query, symbol, file, i);
            if (token.value !== symbol.name || !sameRenameSymbol(await query.resolve(file, i), symbol)) continue;
            await checkCapture(query, symbol, file, i, newName);
            edit.replace(vscode.Uri.file(file.file), sourceRange(file, token.start, token.end), newName);
          }
        }
        if (symbol.kind === "Module" && !symbol.explicit) {
          // An implicit alias is derived from the import path; introduce an
          // explicit alias without changing the package being imported.
          edit.insert(vscode.Uri.file(symbol.index.file), sourcePosition(symbol.index, symbol.literalOffset), newName + " ");
        }
        if (stale(document, query, cancellation) || files.some((index) => vscode.workspace.textDocuments.some(
          (doc) => doc.uri.fsPath === index.file && index.version !== undefined && doc.version !== index.version))) {
          return undefined;
        }
        return edit;
      },
    }),
    vscode.languages.registerCompletionItemProvider(selector, {
      async provideCompletionItems(document, position, cancellation) {
        const root = openIndex(document);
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
        const next = tokens[dotIndex + 1];
        const incompleteDot = member && (!next || next.newline || !/^[a-zA-Z_]\w*$/.test(next.value))
          ? dot.start : undefined;
        const query = request(document, { useCompilerTypes: member, incompleteDot });
        // The caret may be just outside an expression-bodied lambda's scope.
        const context = await query.visible(root, member && dotIndex > 0 ? tokens[dotIndex - 1].start : offset);
        const candidates = member
          ? await query.membersOf(await query.expressionAt(tokens, dotIndex - 1, root, context), root, 0)
          : context.values();
        // A name that means nothing here can be a package to import.
        const base = member ? tokens[dotIndex - 1] : undefined;
        const isPackage = isName(base) && !context.has(base.value) && tokens[dotIndex - 2]?.value !== ".";
        const importable = isPackage || (!member && word) ? await server.imports(document, base?.value) : [];
        const packages = await Promise.all(importable.map(async (option) => ({
          ...option, symbols: isPackage ? await query.exported(option.dir) : undefined,
        })));
        if (cancellation.isCancellationRequested || document.version !== root.version) return undefined;
        const seen = new Set();
        const items = [];
        for (const symbol of candidates) {
          if (seen.has(symbol.name)) continue;
          seen.add(symbol.name);
          items.push(completionItem(symbol.name, symbol));
        }
        for (const { name, path: importPath, edits, symbols } of packages) {
          if (!symbols && context.has(name)) continue;
          for (const symbol of symbols ?? [{ name, kind: "Module", signature: `import "${importPath}"` }]) {
            // The path tells apart packages that have the same name.
            const item = completionItem({ label: symbol.name, description: importPath }, symbol);
            item.additionalTextEdits = edits.map(({ range: { start, end }, newText }) => vscode.TextEdit.replace(
              new vscode.Range(new vscode.Position(start.line, start.character), new vscode.Position(end.line, end.character)),
              newText));
            items.push(item);
          }
        }
        return items;

        function completionItem(label, symbol) {
          const item = new vscode.CompletionItem(label, vscode.CompletionItemKind[symbol.kind]);
          item.detail = symbol.signature.replace(/\s+/g, " ");
          if (symbol.doc) item.documentation = markdown(symbol);
          if (word) {
            const start = document.positionAt(word.start);
            item.range = {
              inserting: new vscode.Range(start, position),
              replacing: new vscode.Range(start, document.positionAt(word.end)),
            };
          }
          return item;
        }
      },
    }, "."),
  ];
}

module.exports = { registerLanguageFeatures, suiteKind };
