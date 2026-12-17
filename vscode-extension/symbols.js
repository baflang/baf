const KEYWORDS = new Set(
  "import pub extern intrinsic fn type struct interface map range var const if else for return break continue switch case default defer spawn baf attr comptime true false nil try catch or".split(" ")
);
const IDENTIFIER = /^[a-zA-Z_][a-zA-Z0-9_]*$/;
const TYPE_NAMES = "void bool str any comparable error i8 i16 i32 i64 u8 u16 u32 u64 f32 f64".split(" ");
const BUILTIN_SIGNATURES = {
  len: ["len(value) i64", "Returns the length of a string, array, slice, or map."],
  cap: ["cap(slice) i64", "Returns the capacity of a slice."],
  make: ["make(Type, sizes...)", "Creates a slice or map."],
  append: ["append(slice, values...)", "Appends values to a slice and returns the resulting slice."],
  new: ["new(Type) *Type", "Allocates a zero-initialized value and returns a pointer to it."],
  delete: ["delete(map, key) void", "Removes a key from a map."],
  copy: ["copy(dst, src) i64", "Copies elements into a slice and returns the number copied."],
  panic: ["panic(value) void", "Terminates the program with a message from an error, string, number, boolean, or nil."],
  fields_of: ["fields_of<T>()", "Lists the fields of a struct at compile time."],
  elem_of: ["elem_of<T>", "Gets the element type at compile time."],
  key_of: ["key_of<T>", "Gets the key type of a map at compile time."],
  val_of: ["val_of<T>", "Gets the value type of a map at compile time."],
  is_same: ["is_same<T, U>() bool", "Tests whether two types are identical at compile time."],
  implements: ["implements<T, I>() bool", "Tests whether a type implements an interface at compile time."],
  has_attr: ["has_attr<T, A>() bool", "Tests whether a type has an attribute at compile time."],
  type_attr: ["type_attr<T, A>()", "Reads a type attribute at compile time."],
};
for (const kind of "bool signed unsigned int float string struct slice map ptr interface".split(" ")) {
  BUILTIN_SIGNATURES[`is_${kind}`] = [`is_${kind}<T>() bool`, "Tests the kind of a type at compile time."];
}
const BUILTINS = [
  ...Array.from(KEYWORDS, (name) => ({ name, kind: "Keyword", signature: name })),
  ...TYPE_NAMES.map((name) => ({ name, kind: "TypeParameter", signature: name })),
  ...Object.entries(BUILTIN_SIGNATURES).map(([name, [signature, doc]]) => ({ name, kind: "Function", signature, doc })),
];

function isName(token) {
  return token && IDENTIFIER.test(token.value) && !KEYWORDS.has(token.value);
}

function adjacentLines(source, end, start) {
  return /^[ \t]*(?:\r?\n[ \t]*)?$/.test(source.slice(end, start));
}

// Keep original offsets. Comments and literals occupy a single range, so
// punctuation in them never affects declaration or scope boundaries.
function tokenize(source) {
  const pattern = /\/\/[^\r\n]*|\/\*[\s\S]*?(?:\*\/|$)|"(?:\\[^\r\n]|[^"\\\r\n])*"?|'(?:\\[^\r\n]|[^'\\\r\n])*'?|[a-zA-Z_]\w*|\d+(?:\.\d+)?|:=|=>|\.\.\.|[^\s]/g;
  const tokens = [];
  const ignored = [];
  const brackets = [];
  const pairs = { ")": "(", "]": "[", "}": "{" };
  let scope;
  let comments = [];
  let previousEnd = 0;
  for (const match of source.matchAll(pattern)) {
    const [value] = match;
    const start = match.index;
    const end = start + value.length;
    const token = { value, start, end, scope, newline: source.slice(previousEnd, start).includes("\n") };
    if (value.startsWith("//") || value.startsWith("/*")) {
      const comment = { ...token, closed: value.startsWith("/*") && value.endsWith("*/") };
      ignored.push(comment);
      const lineStart = source.lastIndexOf("\n", start - 1) + 1;
      if (previousEnd <= lineStart) {
        if (comments.length && !adjacentLines(source, comments.at(-1).end, start)) comments = [];
        comments.push(comment);
      } else if (/^[ \t]*$/.test(source.slice(previousEnd, start))) {
        tokens.at(-1).trailingComment = comment;
      }
      continue;
    }
    if (comments.length && adjacentLines(source, comments.at(-1).end, start)) token.comments = comments;
    comments = [];
    if (value[0] === '"' || value[0] === "'") {
      ignored.push({ ...token, closed: value.length > 1 && value.endsWith(value[0]) });
    }
    previousEnd = end;
    const index = tokens.push(token) - 1;
    if (value === "(" || value === "[" || value === "{") {
      brackets.push(index);
      if (value === "{") scope = token;
    } else if (pairs[value]) {
      // A partially typed call or index should not swallow a closing brace.
      if (value === "}") {
        while (brackets.length && tokens[brackets.at(-1)] !== scope) brackets.pop();
      }
      const open = brackets.at(-1);
      if (tokens[open]?.value === pairs[value]) {
        brackets.pop();
        tokens[open].pair = index;
        token.pair = open;
      }
      if (value === "}" && scope) scope = scope.scope;
    }
  }
  return { tokens, ignored };
}

function angleEnd(tokens, start) {
  let depth = 0;
  for (let i = start; i < tokens.length; i++) {
    const { value } = tokens[i];
    if (value === "<") depth++;
    if (value === ">" && --depth === 0) return i;
    if (value === "{" || value === "}" || value === ";") break;
  }
  return undefined;
}

function declarationEnd(tokens, start, stopAtBlock = false) {
  for (let i = start; i < tokens.length; i++) {
    const token = tokens[i];
    if (token.value === "}" || token.value === ";" || token.newline ||
        (stopAtBlock && (token.value === "{" || token.value === "=>"))) return i;
    if (token.pair > i) i = token.pair;
  }
  return tokens.length;
}

function segments(tokens, start, end) {
  const parts = [];
  let first = start;
  for (let i = start; i < end; i++) {
    const token = tokens[i];
    if (token.value === ",") {
      parts.push([first, i]);
      first = i + 1;
    } else if (token.pair > i) {
      i = token.pair;
    } else if (token.value === "<") {
      i = angleEnd(tokens, i) ?? i;
    }
  }
  if (first < end) parts.push([first, end]);
  return parts;
}

function commentText({ value }) {
  if (value.startsWith("//")) return value.replace(/^\/\/\/?[ \t]?/, "");
  return value.slice(value.startsWith("/**") ? 3 : 2, -2)
    .replace(/^[ \t]*\*[ \t]?/gm, "").trim();
}

function leadingComment(token) {
  return token?.comments?.map(commentText).join("\n").trim() || undefined;
}

function indexSource(source) {
  const { tokens, ignored } = tokenize(source);
  const symbols = [];
  const members = new Map();
  const imports = [];
  const declarations = new Map();
  const value = (i) => tokens[i]?.value;
  const raw = (start, end) => start < end ? source.slice(tokens[start].start, tokens[end - 1].end) : "";

  function afterAttributes(i) {
    while (value(i) === "@") {
      const body = i + (value(i + 2) === "." ? 4 : 2);
      if (value(body) !== "{" || tokens[body].pair === undefined) break;
      i = tokens[body].pair + 1;
      while (value(i) === ";") i++;
    }
    return i;
  }

  function add(nameIndex, kind, signature, extra = {}) {
    const token = tokens[nameIndex];
    if (!isName(token) || token.value === "_") return;
    const symbol = { name: token.value, kind, signature, offset: token.start, ...extra };
    declarations.set(token.start, symbol);
    if (symbol.owner) {
      if (!members.has(symbol.owner)) members.set(symbol.owner, []);
      members.get(symbol.owner).push(symbol);
    } else {
      symbols.push(symbol);
    }
  }

  function parameters(start, end, scopeStart, scopeEnd) {
    const pending = [];
    for (const [first, last] of segments(tokens, start, end)) {
      if (!isName(tokens[first])) continue;
      pending.push(first);
      if (last === first + 1) continue;
      const type = raw(first + 1, last);
      for (const index of pending.splice(0)) {
        add(index, "Variable", `${value(index)} ${type}`, { type, scopeStart, scopeEnd });
      }
    }
  }

  function functionDecl(start, name, owner) {
    const interfaceMethod = Boolean(owner);
    let receiver;
    if (value(name) === "(" && !owner) {
      const close = tokens[name].pair;
      if (close === undefined) return;
      if (!tokens[start].scope && isName(tokens[close + 1]) && ["<", "("].includes(value(close + 2))) {
        receiver = [name + 1, close];
        name = close + 1;
        owner = /^\*?\s*([a-zA-Z_]\w*)/.exec(raw(receiver[0] + 1, receiver[1]))?.[1];
      }
    }
    const named = isName(tokens[name]);
    if (!named && value(name) !== "(") return;
    let params = named ? name + 1 : name;
    let typeParams;
    if (value(params) === "<") {
      typeParams = [params + 1, angleEnd(tokens, params)];
      if (typeParams[1] === undefined) return;
      params = typeParams[1] + 1;
    }
    const close = tokens[params]?.pair;
    if (value(params) !== "(" || close === undefined) return;
    const end = declarationEnd(tokens, close + 1, true);
    const type = raw(close + 1, end);
    if (named) {
      add(name, owner ? "Method" : "Function", raw(start, end), {
        owner, type, public: value(start) === "pub" || interfaceMethod,
        doc: leadingComment(tokens[start]),
      });
    }
    if (["{", "=>"].includes(value(end))) {
      const scopeStart = tokens[params].start;
      const scopeEnd = value(end) === "{" ? tokens[tokens[end].pair]?.end ?? source.length
        : tokens[declarationEnd(tokens, end + 1)]?.start ?? source.length;
      if (receiver) parameters(...receiver, scopeStart, scopeEnd);
      parameters(params + 1, close, scopeStart, scopeEnd);
      if (typeParams) {
        for (const [first, last] of segments(tokens, ...typeParams)) {
          add(first, "TypeParameter", raw(first, last), { scopeStart, scopeEnd });
        }
      }
    }
    return end;
  }

  function importSpec(i, start = i) {
    const explicit = isName(tokens[i]);
    const literal = value(i + Number(explicit));
    if (!literal?.startsWith('"') || !literal.endsWith('"')) return;
    const target = literal.slice(1, -1);
    const name = explicit ? value(i) : target.split("/").at(-1);
    const symbol = {
      name, kind: "Module", signature: `import ${explicit ? name + " " : ""}${literal}`, target, explicit,
      doc: leadingComment(tokens[start]),
    };
    imports.push(symbol);
    if (explicit) declarations.set(tokens[i].start, symbol);
  }

  function variable(start, keyword) {
    const name = keyword + 1;
    if (!isName(tokens[name])) return;
    const end = declarationEnd(tokens, name + 1);
    let assign = name + 1;
    while (assign < end && value(assign) !== "=") assign++;
    const kind = value(keyword) === "const" ? "Constant" : "Variable";
    const scope = tokens[start].scope;
    add(name, kind, raw(start, end), {
      type: raw(name + 1, assign), initializer: assign < end ? raw(assign + 1, end) : undefined,
      public: value(start) === "pub", scopeStart: scope ? tokens[end - 1].end : undefined,
      scopeEnd: scope ? tokens[scope.pair]?.end ?? source.length : undefined,
      doc: leadingComment(tokens[start]),
    });
  }

  function shortDecl(operator) {
    const names = [];
    let i = operator - 1;
    while (isName(tokens[i])) {
      names.unshift(i);
      if (value(i - 1) !== ",") break;
      i -= 2;
    }
    if (!names.length) return;
    const scope = tokens[operator].scope;
    if (!scope) return;
    const control = ["if", "for", "switch"].includes(value(i - 1));
    const end = declarationEnd(tokens, operator + 1, control);
    const nameEnd = tokens[operator].end;
    const initializers = segments(tokens, operator + 1, end);
    const initializerEnd = tokens[end - 1]?.end ?? nameEnd;
    let scopeEnd = tokens[scope.pair]?.end ?? source.length;
    if (control) {
      let body = end;
      while (tokens[body] && !["{", "}"].includes(value(body))) body++;
      if (value(body) === "{") {
        let close = tokens[body].pair;
        if (value(close + 1) === "else" && value(close + 2) === "{") close = tokens[close + 2].pair;
        scopeEnd = tokens[close]?.end ?? source.length;
      }
    }
    for (const [position, name] of names.entries()) {
      const bind = value(operator + 1) === "range" ? undefined : initializers[position];
      add(name, "Variable", raw(name, operator) + " := " + raw(operator + 1, end), {
        initializer: bind ? raw(...bind) : undefined, scopeStart: initializerEnd, scopeEnd,
        doc: leadingComment(tokens[names[0]]),
      });
    }
  }

  for (let i = 0; i < tokens.length; i++) {
    const attributeStart = i;
    if (!tokens[i].scope) i = afterAttributes(i);
    const start = i;
    while (["pub", "attr", "extern", "intrinsic"].includes(value(i)) || (value(i) === "runtime" && value(i + 1) === "fn")) i++;
    const token = tokens[i];
    if (!token) break;
    if (!token.scope && token.value === "import") {
      if (value(i + 1) === "(") {
        const end = tokens[i + 1].pair ?? tokens.length;
        for (i += 2; i < end; i++) {
          importSpec(i);
          if (isName(tokens[i])) i++;
        }
      } else {
        importSpec(i + 1, start);
      }
    } else if (token.value === "fn" && (!token.scope || value(i + 1) === "(")) {
      const end = functionDecl(start, i + 1);
      // Leave the opening brace in the stream for body declarations.
      if (end !== undefined) i = end - 1;
    } else if (token.value === "type" && !token.scope && isName(tokens[i + 1])) {
      const name = i + 1;
      const afterName = value(name + 1) === "<" ? (angleEnd(tokens, name + 1) ?? name) + 1 : name + 1;
      const structure = value(afterName);
      if (!["struct", "interface"].includes(structure)) continue;
      const body = afterName + 1;
      if (value(body) !== "{") continue;
      const end = tokens[body].pair ?? tokens.length;
      add(name, structure === "struct" ? "Struct" : "Interface", raw(start, body), {
        definition: structure === "struct" ? source.slice(tokens[start].start, tokens[end]?.end) : undefined,
        public: value(start) === "pub",
        doc: leadingComment(tokens[start]) ?? leadingComment(tokens[attributeStart]),
      });
      for (let j = body + 1; j < end; j++) {
        const fieldAttributeStart = j;
        if (structure === "struct") j = afterAttributes(j);
        if (j >= end) break;
        const field = j + Number(value(j) === "pub");
        if (!isName(tokens[field])) continue;
        const next = structure === "interface" && value(field + 1) === "("
          ? functionDecl(j, field, value(name)) : declarationEnd(tokens, field + 1);
        if (next === undefined || next <= field) continue;
        if (structure === "struct") {
          const lineEnd = value(next) === ";" && !tokens[next].newline ? next : next - 1;
          const trailingComment = tokens[lineEnd].trailingComment;
          add(field, "Field", raw(j, next), {
            owner: value(name), type: raw(field + 1, next), public: value(j) === "pub",
            doc: leadingComment(tokens[j]) ?? leadingComment(tokens[fieldAttributeStart]) ??
              (trailingComment && commentText(trailingComment)),
          });
        }
        j = next - 1;
      }
      i = end;
    } else if (token.value === "var" || token.value === "const") {
      // Index the declaration without skipping a possible closure initializer.
      variable(start, i);
    } else if (token.value === ":=") {
      shortDecl(i);
    } else if (token.value === "catch" && isName(tokens[i + 1]) && value(i + 2) === "{") {
      add(i + 1, "Variable", `${value(i + 1)} error`, {
        type: "error", scopeStart: tokens[i + 2].start, scopeEnd: tokens[tokens[i + 2].pair]?.end ?? source.length,
      });
    }
  }
  const index = { source, tokens, ignored, symbols, members, imports, declarations };
  for (const symbol of [...declarations.values(), ...imports]) symbol.index = index;
  return index;
}

function visibleSymbols(index, offset) {
  const symbols = new Map();
  for (const symbol of index.symbols) {
    if (symbol.scopeStart === undefined) symbols.set(symbol.name, symbol);
  }
  for (const symbol of index.symbols) {
    if (symbol.scopeStart !== undefined && symbol.scopeStart <= offset && offset < symbol.scopeEnd) {
      symbols.set(symbol.name, symbol);
    }
  }
  return symbols;
}

module.exports = { BUILTINS, indexSource, isName, tokenize, visibleSymbols };
