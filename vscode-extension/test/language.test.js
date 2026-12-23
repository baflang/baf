const assert = require("node:assert/strict");
const fs = require("node:fs/promises");
const os = require("node:os");
const path = require("node:path");
const { test } = require("node:test");
const { registerLanguageFeatures } = require("../language");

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

class WorkspaceEdit {
  changes = [];
  replace(uri, range, text) { this.changes.push({ uri, range, text }); }
  insert(uri, position, text) { this.replace(uri, new Range(position, position), text); }
}

const Uri = { file: (fsPath) => ({ fsPath, scheme: "file" }) };
const cancellation = { isCancellationRequested: false };

function document(file, text) {
  const lines = text.split("\n");
  return {
    uri: Uri.file(file), languageId: "baf", version: 1, isDirty: true,
    getText: () => text,
    positionAt(offset) {
      const prefix = text.slice(0, offset).split("\n");
      return new Position(prefix.length - 1, prefix.at(-1).length);
    },
    offsetAt(position) {
      return lines.slice(0, position.line).reduce((offset, line) => offset + line.length + 1, 0) + position.character;
    },
  };
}

async function fixture(t, sources, compilerHovers = [], expectedHoverSource, imports = () => []) {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), "baf-editor-"));
  t.after(() => fs.rm(root, { recursive: true, force: true }));
  const files = new Map();
  for (const [name, text] of Object.entries(sources)) {
    const file = path.join(root, name);
    await fs.mkdir(path.dirname(file), { recursive: true });
    await fs.writeFile(file, text);
    files.set(name, document(file, text));
  }
  // The production extension invokes the compiler to resolve imports. This
  // fixture supplies the same directory response without requiring a build.
  const compiler = path.join(root, "baf");
  await fs.writeFile(compiler, `#!/usr/bin/env node
console.log(require("node:path").join(__dirname, process.argv[3]));
`, { mode: 0o755 });
  const server = {
    hovers: async (_, source) => expectedHoverSource === undefined || source === expectedHoverSource ? compilerHovers : [],
    imports: async (_, name) => imports(root, name),
  };
  const providers = {};
  const vscode = {
    TextEdit: { replace: (range, newText) => ({ range, newText }) },
    Position, Range, Uri, WorkspaceEdit,
    MarkdownString: class {
      value = "";
      appendCodeblock(text) { this.value += text + "\n"; }
      appendText(text) { this.value += text; }
      appendMarkdown(text) { this.value += text; }
    },
    Hover: class { constructor(contents, range) { Object.assign(this, { contents, range }); } },
    CompletionItem: class { constructor(label, kind) { Object.assign(this, { label, kind }); } },
    CompletionItemKind: { Field: "Field", Function: "Function", Method: "Method", Module: "Module" },
    Location: class { constructor(uri, range) { Object.assign(this, { uri, range }); } },
    workspace: {
      textDocuments: [files.get("main.baf")],
      getWorkspaceFolder: (uri) => uri.fsPath.startsWith(root + path.sep) ? { uri: Uri.file(root) } : undefined,
      findFiles: async () => [...files.values()].map((doc) => doc.uri),
    },
    languages: {
      registerHoverProvider(_, provider) { providers.hover = provider; },
      registerCompletionItemProvider(_, provider) { providers.completion = provider; },
      registerDefinitionProvider(_, provider) { providers.definition = provider; },
      registerRenameProvider(_, provider) { providers.rename = provider; },
    },
  };
  registerLanguageFeatures(vscode, (uri) => ({
    compilerPath: compiler, cwd: path.dirname(uri.fsPath), env: process.env,
  }), server);

  function at(file, fragment, word, last = false) {
    const doc = files.get(file);
    const search = last ? doc.getText().lastIndexOf(fragment) : doc.getText().indexOf(fragment);
    assert.ok(search >= 0, fragment);
    return [doc, doc.positionAt(search + fragment.indexOf(word))];
  }
  function changed(edit, file) {
    const doc = files.get(file);
    let text = doc.getText();
    const changes = edit.changes.filter(({ uri }) => uri.fsPath === doc.uri.fsPath)
      .map(({ range, text }) => ({ start: doc.offsetAt(range.start), end: doc.offsetAt(range.end), text }))
      .sort((a, b) => b.start - a.start);
    for (const change of changes) text = text.slice(0, change.start) + change.text + text.slice(change.end);
    return text;
  }
  return { providers, files, vscode, at, changed };
}

function bindingHovers(source, types) {
  return Object.entries(types).flatMap(([name, type]) =>
    [...source.matchAll(new RegExp(`\\b${name}\\b`, "g"))].map(({ index }) => {
      const start = Buffer.byteLength(source.slice(0, index));
      return { start, end: start + name.length, signatures: [`${name} ${type}`] };
    }));
}

test("local variable hover uses its compiler type even in files without lambdas", async (t) => {
  const source = `import "pkg"
fn main() void {
    _ = "café"
    // The request logger.
    l := pkg.logger()
    _ = l
}
`;
  const { providers, at } = await fixture(t, { "main.baf": source }, bindingHovers(source, { l: "*pkg.Logger" }));
  for (const fragment of ["l :=", "_ = l"]) {
    const hover = await providers.hover.provideHover(...at("main.baf", fragment, "l"), cancellation);
    assert.equal(hover.contents.value, "l *pkg.Logger\nThe request logger.");
  }
});

test("inferred lambda parameter hover also resolves fields and interface methods", async (t) => {
  const source = `import lib "pkg"
fn main() void {
    lib.handle((w, r) => {
        w.write(r.method)
    })
}
`;
  const { providers, at, files } = await fixture(t, {
    "main.baf": source,
    "pkg/api.baf": `pub type Writer interface {
    write(value str) void
}
pub type Request struct {
    pub method str // HTTP method.
}
pub fn handle(f fn(Writer, *Request) void) void {}
`,
  }, bindingHovers(source, { w: "lib.Writer", r: "*lib.Request" }));
  for (const [fragment, name, signature] of [
    ["(w, r)", "w", "w lib.Writer"], ["(w, r)", "r", "r *lib.Request"],
    ["w.write", "w", "w lib.Writer"], ["r.method", "r", "r *lib.Request"],
    ["w.write", "write", "write(value str) void"], ["r.method", "method", "pub method str\nHTTP method."],
  ]) {
    const hover = await providers.hover.provideHover(...at("main.baf", fragment, name), cancellation);
    assert.equal(hover.contents.value.trim(), signature);
  }
  const doc = files.get("main.baf");
  const position = doc.positionAt(source.indexOf("r.method") + 1);
  const hover = await providers.hover.provideHover(doc, position, cancellation);
  assert.equal(hover.contents.value.trim(), "r *lib.Request");
});

test("member completion uses compiler types of inferred lambda parameters in unfinished selectors", async (t) => {
  const api = `pub type Writer interface {
    write(value str) void
}
pub type URL struct {
    pub path str
}
pub type Request struct {
    pub method str // HTTP method.
    pub url URL
    secret str
}
pub fn handle(f fn(Writer, *Request) void) void {}
`;
  for (const [body, fragment, member, kind] of [
    ["{ _ = r. }", "r.", "method", "Field"],
    ["{ w.\n        _ = r }", "w.", "write", "Method"],
    ["{ _ = r.met }", "r.met", "method", "Field"],
    ["{ _ = r.url. }", "r.url.", "path", "Field"],
    ["r.", "r.", "method", "Field"],
  ]) {
    const source = `import lib "pkg"\nfn main() void {\n    _ = "café"\n    lib.handle((w, r) => ${body})\n}\n`;
    const offset = source.indexOf(fragment) + fragment.length;
    const overlay = fragment.endsWith(".") ? source.slice(0, offset - 1) + " " + source.slice(offset) : source;
    const { providers, files } = await fixture(t, { "main.baf": source, "pkg/api.baf": api },
      bindingHovers(source, { w: "lib.Writer", r: "*lib.Request" }), overlay);
    const doc = files.get("main.baf");
    const position = doc.positionAt(offset);
    const items = await providers.completion.provideCompletionItems(doc, position, cancellation);
    const item = items.find(({ label }) => label === member);
    assert.equal(item?.kind, kind, body);
    assert.ok(items.every(({ label }) => label !== "secret"), body);
    if (member === "method") assert.match(item.documentation.value, /HTTP method\./);
    if (fragment === "r.met") {
      assert.deepEqual(item.range.replacing, new Range(doc.positionAt(offset - 3), position));
    }
    assert.equal(doc.getText(), source);
  }
});

test("completion of a package that is not imported adds its import", async (t) => {
  const edit = { range: { start: { line: 0, character: 0 }, end: { line: 0, character: 0 } }, newText: 'import "pkg"\n\n' };
  const imports = (root, name) => [undefined, "pkg"].includes(name)
    ? [{ name: "pkg", path: "pkg", dir: path.join(root, "pkg"), edits: [edit] }] : [];
  const sources = (body) => ({
    "main.baf": `fn main() void {\n    ${body}\n}\n`,
    "pkg/api.baf": "pub fn hello() void {}\nfn hidden() void {}\n",
    "pkg/api.test.baf": "pub fn test_only() void {}\n",
  });
  async function complete(body) {
    const { providers, files } = await fixture(t, sources(body), [], undefined, imports);
    const doc = files.get("main.baf");
    const position = doc.positionAt(doc.getText().indexOf(body) + body.length);
    return providers.completion.provideCompletionItems(doc, position, cancellation);
  }
  const expected = [{ range: new Range(new Position(0, 0), new Position(0, 0)), newText: 'import "pkg"\n\n' }];
  for (const body of ["pkg.", "pkg.he"]) {
    const items = await complete(body);
    assert.deepEqual(items.map(({ label }) => label), [{ label: "hello", description: "pkg" }]);
    assert.deepEqual(items[0].additionalTextEdits, expected);
  }
  const item = (await complete("pk")).find(({ label }) => label.label === "pkg");
  assert.equal(item.kind, "Module");
  assert.deepEqual(item.additionalTextEdits, expected);
  // A variable hides the package.
  assert.deepEqual(await complete("pkg := 1\n    pkg."), []);
});

test("package hover and definitions resolve imports and unsaved sibling declarations", async (t) => {
  const { providers, files, vscode, at } = await fixture(t, {
    "main.baf": 'import lib "pkg"\nfn main() void { lib.hello() }\n',
    "pkg/doc.baf": '//! Package API.\n//!\n//! Use `hello` to get started.\n',
    "pkg/api.baf": '// Says hello.\npub fn hello() void {}\n',
    "pkg/extra.baf": '//! More package information.\n',
  });
  const hover = await providers.hover.provideHover(...at("main.baf", "lib.hello", "lib"), cancellation);
  assert.match(hover.contents.value, /Package API\.\n\nUse `hello`/);
  assert.match(hover.contents.value, /More package information/);
  const importHover = await providers.hover.provideHover(...at("main.baf", '"pkg"', "pkg"), cancellation);
  assert.equal(importHover.contents.value, hover.contents.value);

  const api = files.get("pkg/api.baf");
  const unsaved = document(api.uri.fsPath, "\n\n" + api.getText());
  vscode.workspace.textDocuments.push(unsaved);
  const definition = await providers.definition.provideDefinition(...at("main.baf", "lib.hello", "hello"), cancellation);
  assert.equal(definition.uri.fsPath, api.uri.fsPath);
  assert.deepEqual(definition.range.start, new Position(3, 7));
  assert.deepEqual(definition.range.end, new Position(3, 12));
  const pkg = await providers.definition.provideDefinition(...at("main.baf", '"pkg"', "pkg"), cancellation);
  assert.equal(pkg.uri.fsPath, files.get("pkg/doc.baf").uri.fsPath);
});

test("rename follows public declarations across aliases and unopened files", async (t) => {
  const { providers, files, at, changed } = await fixture(t, {
    "main.baf": 'import "pkg"\nfn main() void { pkg.hello() }\n',
    "pkg/api.baf": 'pub fn hello() void {}\n',
    "pkg/api.test.baf": 'fn test_hello() void { hello() }\n',
    "pkg/api.bench.baf": 'fn bench_hello() void { hello() }\n',
    "client/client.baf": 'import lib "pkg"\nfn run() void { lib.hello() }\n',
    "other/other.baf": 'pub fn hello() void {}\nfn use() void { hello() }\n',
  });
  const edit = await providers.rename.provideRenameEdits(...at("main.baf", "pkg.hello", "hello"), "greet", cancellation);
  assert.equal(changed(edit, "main.baf"), 'import "pkg"\nfn main() void { pkg.greet() }\n');
  assert.equal(changed(edit, "pkg/api.baf"), 'pub fn greet() void {}\n');
  assert.equal(changed(edit, "pkg/api.test.baf"), 'fn test_hello() void { greet() }\n');
  assert.equal(changed(edit, "pkg/api.bench.baf"), 'fn bench_hello() void { greet() }\n');
  assert.equal(changed(edit, "client/client.baf"), 'import lib "pkg"\nfn run() void { lib.greet() }\n');
  assert.equal(changed(edit, "other/other.baf"), files.get("other/other.baf").getText());

  const alias = await providers.rename.provideRenameEdits(...at("main.baf", "pkg.hello", "pkg"), "lib", cancellation);
  assert.equal(changed(alias, "main.baf"), 'import lib "pkg"\nfn main() void { lib.hello() }\n');
});

test("local renames respect shadows, multi-target declarations, closures, comments and strings", async (t) => {
  const source = `fn pair() (i64, i64) { return 1, 2 }
fn main() void {
    x := 1
    x, y := pair()
    {
        x := 2
        _ = x
    }
    f := x => x + 1
    _ = f(x)
    _ = y // x
    _ = "x"
}
`;
  const { providers, at, changed } = await fixture(t, { "main.baf": source });
  const edit = await providers.rename.provideRenameEdits(...at("main.baf", "x := 1", "x"), "value", cancellation);
  assert.equal(changed(edit, "main.baf"), source.replace("x := 1", "value := 1")
    .replace("x, y :=", "value, y :=").replace("f(x)", "f(value)"));
  const lambda = await providers.rename.provideRenameEdits(...at("main.baf", "x =>", "x"), "input", cancellation);
  assert.equal(changed(lambda, "main.baf"), source.replace("x => x", "input => input"));
  await assert.rejects(providers.rename.provideRenameEdits(...at("main.baf", "x := 1", "x"), "y", cancellation), /already exists/);
  await assert.rejects(providers.rename.provideRenameEdits(...at("main.baf", "x := 1", "x"), "if", cancellation), /valid Baf identifier/);
});

test("field and method renames use the receiver type and named initializer keys", async (t) => {
  const source = `type A struct { value i64 }
type B struct { value i64 }
fn (a *A) get() i64 { return a.value }
fn (b *B) get() i64 { return b.value }
fn main() void {
    value := 1
    a := A{value: value}
    b := B{value: value}
    _ = a.value + b.value
    _ = a.get() + b.get()
}
`;
  const { providers, at, changed } = await fixture(t, { "main.baf": source });
  const edit = await providers.rename.provideRenameEdits(...at("main.baf", "a.value", "value"), "amount", cancellation);
  assert.equal(changed(edit, "main.baf"), source.replace("A struct { value", "A struct { amount")
    .replace("A{value:", "A{amount:").replaceAll("a.value", "a.amount"));
  const method = await providers.rename.provideRenameEdits(...at("main.baf", "a.get()", "get"), "read", cancellation);
  assert.equal(changed(method, "main.baf"), source.replace("(a *A) get", "(a *A) read").replace("a.get()", "a.read()"));
});

test("definitions and renames resolve fields of indexed values and range variables", async (t) => {
  const source = `type Item struct { count i64 }
fn make_item() (Item, error) { return Item{}, nil }
fn main() void {
    items := []Item{Item{count: 1}}
    _ = items[0].count
    for _, item := range items {
        _ = item.count
    }
    item, err := make_item()
    _ = err
    _ = item.count
}
`;
  const { providers, at, changed } = await fixture(t, { "main.baf": source });
  const definition = await providers.definition.provideDefinition(...at("main.baf", "items[0].count", "count"), cancellation);
  assert.deepEqual(definition.range.start, new Position(0, 19));
  const edit = await providers.rename.provideRenameEdits(...at("main.baf", "item.count", "count"), "size", cancellation);
  assert.equal(changed(edit, "main.baf"), source.replaceAll("count", "size"));
});

test("switch clauses and type annotations have separate scopes", async (t) => {
  const source = `type Record struct { size i64 }
fn main() void {
    var Record Record
    _ = Record
    switch 1 {
    case 1:
        value := 1
        _ = value
    case 2:
        value := 2
        _ = value
    }
}
`;
  const { providers, at, changed } = await fixture(t, { "main.baf": source });
  const edit = await providers.rename.provideRenameEdits(...at("main.baf", "type Record", "Record"), "Entry", cancellation);
  assert.equal(changed(edit, "main.baf"), source.replace("type Record", "type Entry").replace("var Record Record", "var Record Entry"));
  const clause = await providers.rename.provideRenameEdits(...at("main.baf", "value := 1", "value"), "first", cancellation);
  assert.equal(changed(clause, "main.baf"), source.replace("value := 1", "first := 1").replace("_ = value", "_ = first"));
});

test("rename rejects sibling collisions even when that file has no old-name references", async (t) => {
  const { providers, at } = await fixture(t, {
    "main.baf": "fn old_name() void {}\nfn main() void { old_name() }\n",
    "other.baf": "fn new_name() void {}\n",
  });
  await assert.rejects(providers.rename.provideRenameEdits(...at("main.baf", "fn old_name", "old_name"),
    "new_name", cancellation), /already exists/);
});

test("renaming a target-specific API updates alternate implementations", async (t) => {
  const { providers, at, changed } = await fixture(t, {
    "main.baf": "",
    "pkg/api.linux_x86_64.baf": "pub fn load() void {}\n",
    "pkg/api.linux_aarch64.baf": "pub fn load() void {}\n",
    "client/client.linux_aarch64.baf": 'import "pkg"\nfn run() void { pkg.load() }\n',
  });
  const edit = await providers.rename.provideRenameEdits(...at("pkg/api.linux_x86_64.baf", "fn load", "load"),
    "read", cancellation);
  assert.equal(changed(edit, "pkg/api.linux_x86_64.baf"), "pub fn read() void {}\n");
  assert.equal(changed(edit, "pkg/api.linux_aarch64.baf"), "pub fn read() void {}\n");
  assert.equal(changed(edit, "client/client.linux_aarch64.baf"), 'import "pkg"\nfn run() void { pkg.read() }\n');
});

test("fields and types after an attribute function call resolve", async (t) => {
  const source = `import "pkg"
@pkg.text(.min(3), {a: 1})
type User struct {
    @pkg.text(.req)
    @pkg.Note{text: "x"}
    @pkg.Check<pkg.Pair<str, []pkg.List<str>>>{run: x => { return true }}
    @pkg.custom(x => { return nil })
    name str
}
fn main(u User) void {
    _ = u.name
}
`;
  const { providers, at } = await fixture(t, {
    "main.baf": source,
    "pkg/api.baf": `pub attr type Text struct {}
// Makes a Text.
pub attr fn text() Text { return Text{} }
`,
  }, bindingHovers(source, { u: "User" }));
  const field = await providers.hover.provideHover(...at("main.baf", "u.name", "name"), cancellation);
  assert.match(field.contents.value, /name str/);
  const func = await providers.hover.provideHover(...at("main.baf", "pkg.text(.req)", "text"), cancellation);
  assert.match(func.contents.value, /attr fn text\(\) Text/);
});
