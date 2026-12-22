# Enums

Baf gets one `enum` declaration, built in two phases. Phase 1 adds enums backed by an integer
type (the roadmap's "primitive-backed unions"). Phase 2 lets variants carry payloads ("tagged
unions") without changing the syntax or the `switch` rules of phase 1.

## Why one feature, primitives first

The standard library imitates enums with groups of `i64` constants (`json.kind_*`, `log.kind_*`,
`os/signal`, `regexp`). Nothing ties a value to its group, `switch` cannot tell when a case is
missing, and nothing maps a value back to its name. These constants appear in public signatures,
so fixing them belongs with the other API-shaping features.

Phase 1 needs no runtime or collector changes. A tagged union with mixed pointer and scalar
payloads does: the collector scans precisely, so two variants cannot share a word that one of them
uses as a pointer and the other as a scalar. That design (see Phase 2) should not hold up phase 1.

## Phase 1: integer-backed enums

```baf
pub type Kind enum u8 {
	null
	bool
	number = 4
	string
}
```

- `type Name enum [T] { ... }`. `enum` is a keyword only in this position. `T` is the backing
  integer type and defaults to the smallest unsigned type that holds every value (the smallest
  signed type when a value is negative).
- Variants are `snake_case` values, separated by newlines or commas. A variant without `= value`
  takes the previous value plus one, starting at 0. Values are integer constant expressions, must
  fit `T`, and must be distinct.
- One variant must have the value 0. Memory is zeroed, so the zero value of every enum is then a
  variant, and an exhaustive `switch` can rely on that.
- `pub` on the type exports its variants.

### Values

- `Kind.number`, or `pkg.Kind.number` from another package.
- `.number` wherever the expected type is a single enum type: a declared variable or constant, an
  assignment, a call argument, a return value, a composite literal element, a comparison with an
  enum value, and a `switch` case. This follows the rule for context-typed struct literals.
- Variants are compile-time constants, so `const k = Kind.bool` works.

### Distinct type

- An enum is not an integer. There is no arithmetic, no ordering (`<`), no bitwise operators, no
  `++`, and integer literals do not convert to it implicitly.
- `==` and `!=` compare two values of the same enum. Enums are `comparable`: they can be map keys
  and satisfy `comparable` type parameters.
- `u8(k)` (any integer type) converts an enum to its value.
- `Kind(x)` from an integer is allowed only for a constant `x` that is one of the variants, and is
  checked at compile time. Decoding untrusted values is phase 1b (`enum_from`, below).

### Exhaustive switch

```baf
switch k {
case .null, .bool:
	...
case .number:
	...
case .string:
	...
}
```

- A `switch` on an enum value must list every variant or have a `default` case.
- Case expressions must be constants of the enum type. Listing a variant twice is an error.
- A `switch` that lists every variant and returns from each case ends its function, like one with a
  `default`.

### Representation

An enum is its own type in sema, sharing the representation of its backing integer in codegen: the
same LLVM type, layout, map hashing, and garbage-collector descriptor (none, as it holds no
references). Stored in `any` or an interface, it has its own dynamic type, so `unbox<Kind>` and
`switch type` tell it apart from `u8`.

### Phase 1b

Implemented:

- `enum_from<Kind>(x) (Kind, bool)` converts any plain integer at run time without truncation, failing for non-variants.
- Reflection: `e.name()` returns the active variant's name as `str` (shadowed if the enum defines a `name` method; constant-evaluated when `e` is a compile-time constant), `comptime for v := range variants_of<Kind>()` (with `v.name`, `v.has_payload`, and `v.value` for unit variants; supported in both blocks and `switch`), and `is_enum<T>()`.
- Methods on enum types (value and pointer receivers, generic methods, and implicit interface satisfaction). Method names may not collide with variant names.
- Migrate `json`, `log/attr` and other `kind_*` constant groups. Done: `json.Kind`, `log.Kind`,
  `toml.Kind` and `regexp.Syntax`, and private state and opcode groups in `regexp`, `toml`, `csv`,
  `flate` and the HTTP mux. Bit flags, assertion kinds used as bit positions, compression levels,
  and values stored in atomics stay integers.
- Open sets such as signal numbers and errno stay constants: a closed enum is the wrong model for
  values the kernel can extend.

## Phase 2: payloads (tagged unions)

Implemented.

```baf
pub type Value enum {
	null
	bool(bool)
	number(f64)
	string(str)
	array([]Value)
	object(map[str]Value)
}
```

- A variant carries at most one value, `name(T)`; use a struct for several. Variants without a
  payload can be mixed in. An enum with payloads takes no backing type and no explicit values: its
  tags are the variants' positions, so the first variant, with a zero payload, is the zero value.
- Construction: `Value.number(1.5)`, `pkg.Value.number(1.5)`, or `.number(1.5)` with an expected
  type. Variants without payloads are constants as in phase 1: `Value.null`, `.null`.
- Matching: `case .number(n):` binds the payload in that case. It must be the case's only pattern.
  `case .number(_):` or just `case .number:` match without binding, and can be listed with others.
  Exhaustiveness and `default` work as in phase 1. The parser gives a switch with a binding case a
  hidden variable holding the switched value, as it does for `switch type`, and each binding case
  starts with `n := <hidden variable>`, which the checker types as the payload.
- Values, not references: stored inline with a tag, no allocation, copied on assignment.
- Values cannot be compared, so they are not `comparable` and cannot be map keys: comparing would
  need payload equality, which slices and maps do not have. Use a `switch`.
- An enum cannot hold itself in place, directly or through structs and arrays; through a pointer,
  slice or map is fine (`array([]Value)` above).

### Representation

An enum with payloads is a struct to the rest of the compiler: its tag, then `ptr_slots` pointer
words, then `scalar_slots` 8-byte scalar words. A payload is split into 8-byte words, each a pointer
exactly when the collector's descriptor for the payload type traces it (`sema_detail::payload_words`
computes this for sema and codegen alike). A variant's pointer words go in the pointer slots from
the first, and its other words in the scalar slots, so each word of the struct is a pointer for
every variant or for none, and the struct's ordinary descriptor describes it exactly. The slot
counts are the most any variant needs.

```text
Value: tag u8 | p0 *u8 | s0 u64 | s1 u64                     (32 bytes)
  .string(s):  p0 = s.data, s0 = s.len
  .array(a):   p0 = a.data, s0 = a.len, s1 = a.cap
  .number(f):  s0 = bits of f
```

This costs some space against full overlap but changes nothing in the collector, and layout,
copying, boxing into `any`, escape analysis and root tracking all reuse the struct paths. Codegen
moves a payload between its own representation and the slots through an array of words on the
stack, with no allocation in between. Sema keeps struct-only operations (literals, field access,
methods) away from these structs.

### Implemented extensions

- Methods on plain, payload, and generic enums (value and pointer receivers, generic methods, and implicit interface satisfaction).
- Generic enums, such as `Result<T, E>`, monomorphized per instantiation (with in-place recursion checks per concrete type).
- Equality (`==` / `!=`), `comparable`, and map keys for payload enums whose payload types are all `comparable`. In maps, float payloads compare by bits, matching scalar float keys.
- Interfaces stay the tool for open sets and for heap objects with behavior. Errors stay an
  interface: error wrapping builds on `switch type`, and `try`, `catch` and `or` already cover
  `Option` and `Result`.
