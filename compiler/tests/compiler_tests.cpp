#include "diag/diagnostic.hpp"
#include "baf_runtime.h"
#include "driver/driver.hpp"
#include "driver/project.hpp"
#include "format/formatter.hpp"
#include "lexer/lexer.hpp"
#include "parser/parser.hpp"
#include "sema/typechecker.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <vector>

// These tests link the C++ runtime without std/runtime, which defines this in programs.
extern "C" int32_t baf_rt_memcmp(const void* a, const void* b, uint64_t n) {
    const auto* x = static_cast<const uint8_t*>(a);
    const auto* y = static_cast<const uint8_t*>(b);
    for (uint64_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::println(stderr, "FAIL {}:{} EXPECT_TRUE({})", __FILE__, __LINE__, #cond);     \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        auto va = (a);                                                                         \
        auto vb = (b);                                                                         \
        if (!(va == vb)) {                                                                     \
            std::println(stderr, "FAIL {}:{} EXPECT_EQ({}, {})", __FILE__, __LINE__, #a, #b);  \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (false)

void test_lexer_asi_and_keywords() {
    using namespace baf_lang;
    DiagnosticEngine diag;
    std::string_view src =
        "pub fn foo() i64 {\n"
        "    x := 42\n"
        "    y := 0x10\n"
        "    public := 1\n"
        "    s := \"hi\\n\"\n"
        "    m := map[str]i64{}\n"
        "    _ = try\n"
        "    _ = catch\n"
        "    _ = or\n"
        "    return x + y + public\n"
        "}\n";
    Lexer lex(src, diag);
    auto toks = lex.tokenize();
    EXPECT_TRUE(!diag.has_errors());

    bool saw_pub = false;
    bool saw_public_ident = false;
    bool saw_fn = false;
    bool saw_map = false;
    bool saw_try = false;
    bool saw_catch = false;
    bool saw_or = false;
    bool saw_asi_semi = false;
    bool saw_hex = false;
    for (const auto& t : toks) {
        if (t.kind == TokenKind::KwPub) saw_pub = true;
        if (t.kind == TokenKind::Ident && t.lexeme == "public") saw_public_ident = true;
        if (t.kind == TokenKind::KwFn) saw_fn = true;
        if (t.kind == TokenKind::KwMap) saw_map = true;
        if (t.kind == TokenKind::KwTry) saw_try = true;
        if (t.kind == TokenKind::KwCatch) saw_catch = true;
        if (t.kind == TokenKind::KwOr) saw_or = true;
        if (t.kind == TokenKind::Semicolon && t.is_asi) saw_asi_semi = true;
        if (t.kind == TokenKind::IntLit && t.int_val == 16) saw_hex = true;
    }
    EXPECT_TRUE(saw_pub);
    EXPECT_TRUE(saw_public_ident);
    EXPECT_TRUE(saw_fn);
    EXPECT_TRUE(saw_map);
    EXPECT_TRUE(saw_try);
    EXPECT_TRUE(saw_catch);
    EXPECT_TRUE(saw_or);
    EXPECT_TRUE(saw_asi_semi);
    EXPECT_TRUE(saw_hex);
}

void test_formatter() {
    using namespace baf_lang;
    const std::string_view input =
        "  // keep this comment  \r\n"
        "import( \"fmt\"; \"time\" )\n"
        "type Box<T> struct{pub x * T;longer [] T\n"
        "\n"
        "@Field{} x2 map [str] T; ab fn (T) (T,error)}\n"
        "fn run( ) void { v:=Box<Box<i64>>{x:nil}; x:=3*- -2\n"
        "    fmt.printf( \"// literal  \",\n"
        "      x)\n"
        "    p:=new(\n"
        "       Box<i64>)\n"
        "    q:=make([]i64,\n"
        "      3)\n"
        "    if x<5{ _=x[0:1];}else{_=&p}\n"
        "    switch x{case 1: x++; default: x--}\n"
        "    for i:=0;i<4;i++{ x+=i }\n"
        "    a:=[]i64{1,2,\n"
        "      3}; f:=(x i64,)=>{return x}\n"
        "}  ";
    const std::string_view expected =
        "// keep this comment\n"
        "import (\n"
        "\t\"fmt\"\n"
        "\t\"time\"\n"
        ")\n"
        "type Box<T> struct {\n"
        "\tpub x  *T\n"
        "\tlonger []T\n"
        "\n"
        "\t@Field{}\n"
        "\tx2 map[str]T\n"
        "\tab fn(T) (T, error)\n"
        "}\n"
        "fn run() void {\n"
        "\tv := Box<Box<i64>>{x: nil}\n"
        "\tx := 3 * - -2\n"
        "\tfmt.printf(\n"
        "\t\t\"// literal  \",\n"
        "\t\tx,\n"
        "\t)\n"
        "\tp := new(\n"
        "\t\tBox<i64>,\n"
        "\t)\n"
        "\tq := make(\n"
        "\t\t[]i64,\n"
        "\t\t3,\n"
        "\t)\n"
        "\tif x < 5 {\n"
        "\t\t_ = x[0:1]\n"
        "\t} else {\n"
        "\t\t_ = &p\n"
        "\t}\n"
        "\tswitch x {\n"
        "\tcase 1:\n"
        "\t\tx++\n"
        "\tdefault:\n"
        "\t\tx--\n"
        "\t}\n"
        "\tfor i := 0; i < 4; i++ {\n"
        "\t\tx += i\n"
        "\t}\n"
        "\ta := []i64{\n"
        "\t\t1, 2,\n"
        "\t\t3,\n"
        "\t}\n"
        "\tf := (x i64) => {\n"
        "\t\treturn x\n"
        "\t}\n"
        "}\n";
    auto formatted = format_source(input);
    if (!formatted) {
        std::println(stderr, "formatter rejected valid source: {}", formatted.error());
        ++g_failures;
        return;
    }
    if (*formatted != expected) {
        std::println(stderr, "formatter result differs from expected:\n{}", *formatted);
        ++g_failures;
    }
    EXPECT_EQ(format_source(*formatted), formatted);
    const auto empty = format_source(" \n\t");
    EXPECT_TRUE(empty.has_value() && *empty == "\n");

    auto invalid = format_source("fn broken( void {", "broken.baf");
    EXPECT_TRUE(!invalid.has_value());
    if (!invalid) EXPECT_TRUE(invalid.error().contains("broken.baf:"));

    const std::string_view multiline =
        "fn f() void {\n"
        "    x := f(\n"
        "        1 /* keep */)\n"
        "    y := g(x => {\n"
        "        return x\n"
        "    })\n"
        "    if x > 0 &&\n"
        "        y < 10 {\n"
        "        return\n"
        "    }\n"
        "}\n";
    auto other = format_source(multiline);
    EXPECT_TRUE(other.has_value());
    if (other) {
        EXPECT_TRUE(other->contains("\t\t1, /* keep */\n\t)"));
        EXPECT_TRUE(other->contains("\ty := g(x => {\n\t\treturn x\n\t})"));
        EXPECT_TRUE(other->contains("\t\ty < 10 {\n\t\treturn\n\t}"));
        EXPECT_EQ(format_source(*other), other);
    }
}

void test_parser_disambiguation_and_methods() {
    using namespace baf_lang;
    DiagnosticEngine diag;
    std::string_view src =
        "import \"fmt\"\n"
        "pub type Node struct {\n"
        "    pub val i64\n"
        "    next *Node\n"
        "}\n"
        "fn (n *Node) get_val() i64 {\n"
        "    if n == nil {\n"
        "        return 0\n"
        "    }\n"
        "    xs := []i64{1, 2, 3}\n"
        "    for i, v := range xs {\n"
        "        if i == 2 {\n"
        "            break\n"
        "        }\n"
        "        _ = v\n"
        "    }\n"
        "    m := make(map[str]i64)\n"
        "    val, ok := m[\"k\"]\n"
        "    _ = val\n"
        "    _ = ok\n"
        "    p := new(Node)\n"
        "    _ = p\n"
        "    fmt.println(\"ok\")\n"
        "    return n.val\n"
        "}\n";
    Lexer lex(src, diag);
    auto toks = lex.tokenize();
    Parser parser(toks, diag);
    auto file = parser.parse_file();
    EXPECT_TRUE(file.has_value());
    EXPECT_TRUE(!diag.has_errors());
    EXPECT_EQ(file->imports.size(), size_t{1});
    EXPECT_EQ(file->decls.size(), size_t{2});
}

// Reports the diagnostics of checking one file, or "" when it checks.
std::string enum_check(std::string_view src) {
    using namespace baf_lang;
    DiagnosticEngine diag;
    Lexer lex(src, diag);
    auto toks = lex.tokenize();
    Parser parser(toks, diag);
    auto file = parser.parse_file();
    if (file) {
        TypeChecker tc(diag);
        (void)tc.check(*file);
    }
    return diag.has_errors() ? diag.format_all("enum.baf") : std::string{};
}

void test_enums() {
    using namespace baf_lang;
    const std::string kind = "type Kind enum u8 { a, b = 4, c }\n";

    // Variants, context-typed `.name`, conversions out, and exhaustive switches.
    EXPECT_EQ(enum_check(kind +
                         "const k0 = Kind.c\n"
                         "const k1 Kind = .b\n"
                         "type S struct { k Kind }\n"
                         "fn f(k Kind) i64 {\n"
                         "    switch k {\n"
                         "    case .a, Kind.b:\n"
                         "        return 1\n"
                         "    case .c:\n"
                         "        return i64(k)\n"
                         "    }\n"
                         "}\n"
                         "fn g() Kind { return .c }\n"
                         "fn main() void {\n"
                         "    var k Kind\n"
                         "    k = .b\n"
                         "    _ = f(.a) + f(k0) + f(Kind(5))\n"
                         "    _ = S{k: .a}\n"
                         "    _ = []Kind{.a, k1}\n"
                         "    m := map[Kind]u8{.a: u8(g())}\n"
                         "    _ = m[.c]\n"
                         "    _ = k == .a && .b != k\n"
                         "}\n"),
              std::string{});

    // A missing variant, unless there is a default.
    EXPECT_TRUE(enum_check(kind + "fn f(k Kind) void {\n    switch k {\n    case .a:\n    }\n}\n")
                    .contains("does not handle variants .b, .c; add cases or a 'default' case"));
    EXPECT_EQ(enum_check(kind + "fn f(k Kind) void {\n    switch k {\n    case .a:\n    default:\n    }\n}\n"),
              std::string{});

    const std::pair<std::string_view, std::string_view> errors[] = {
        {"fn f(k Kind) void {\n    switch k {\n    case .a, .b, .c, .b:\n    }\n}\n", "duplicate case '.b'"},
        {"fn f() void {\n    _ = Kind.a + Kind.b\n}\n", "arithmetic operator requires"},
        {"fn f() void {\n    _ = Kind.a | Kind.b\n}\n", "integer/bitwise operator requires"},
        {"fn f() void {\n    _ = Kind.a < Kind.b\n}\n", "relational comparison requires"},
        {"fn f() void {\n    var k Kind = 1\n    _ = k\n}\n", "cannot assign 'i64'"},
        {"fn f() void {\n    _ = Kind.a == 0\n}\n", "cannot compare 'Kind' and 'i64'"},
        {"fn f() void {\n    k := Kind.a\n    k++\n}\n", "must be numeric"},
        {"fn f() void {\n    _ = Kind.d\n}\n", "enum 'Kind' has no variant 'd'"},
        {"fn f() void {\n    k := .a\n    _ = k\n}\n", "cannot infer the enum type of '.a'"},
        {"fn f() void {\n    var n i64 = .a\n    _ = n\n}\n", "cannot use '.a' where 'i64' is expected"},
        {"fn f(n i64) void {\n    _ = Kind(n)\n}\n", "needs a constant"},
        {"fn f() void {\n    _ = Kind(2)\n}\n", "2 is not a variant of enum 'Kind'"},
        {"fn f(xs []i64) void {\n    _ = xs[Kind.a]\n}\n", "slice index must be integer"},
        {"type E enum { a = 1, b }\n", "needs a variant with the value 0"},
        {"type E enum { a, b = 0 }\n", "have the same value 0"},
        {"type E enum { a, a = 3 }\n", "duplicate variant 'a'"},
        {"type E enum u8 { a, b = 256 }\n", "value 256 of variant 'b' does not fit 'u8'"},
        {"type E enum i8 { a = -129, b = 0 }\n", "value -129 of variant 'a' does not fit 'i8'"},
        {"type E enum f64 { a }\n", "must be backed by an integer type"},
        {"type E enum {}\n", "has no variants"},
    };
    for (const auto& [body, want] : errors) {
        const std::string got = enum_check(kind + std::string(body));
        if (!got.contains(want)) {
            std::println(stderr, "FAIL enum diagnostic: want '{}' in:\n{}", want, got);
            ++g_failures;
        }
    }

    // The backing type defaults to the smallest that holds every value.
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type A enum { x, y = 255 }\n"
            "type B enum { x, y = 256 }\n"
            "type C enum { x = -1, y }\n"
            "type D enum { x, y = 0x100000000 }\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        const auto& enums = sema->packages[0].named_enums;
        EXPECT_TRUE(enums.at("A")->kind == TypeKind::U8);
        EXPECT_TRUE(enums.at("B")->kind == TypeKind::U16);
        EXPECT_TRUE(enums.at("C")->kind == TypeKind::I8);
        EXPECT_TRUE(enums.at("D")->kind == TypeKind::U64);
    }

    // The formatter spaces `.name` as an operand.
    {
        const auto out = format_source("type E enum {a,b=2}\nfn f(e E) E {\nswitch e{case .a: return .b\ndefault: return E.a}\n}\n");
        EXPECT_TRUE(out.has_value());
        if (out) {
            EXPECT_EQ(*out, std::string("type E enum {\n\ta, b = 2\n}\nfn f(e E) E {\n\tswitch e {\n\tcase .a:\n"
                                        "\t\treturn .b\n\tdefault:\n\t\treturn E.a\n\t}\n}\n"));
        }
    }
}

void test_payload_enums() {
    using namespace baf_lang;
    const std::string value = "type V enum { none, num(f64), text(str), list([]V) }\n";

    EXPECT_EQ(enum_check(value +
                         "const nothing = V.none\n"
                         "var g V = .none\n"
                         "fn f(v V) i64 {\n"
                         "    switch v {\n"
                         "    case .none, .list(_):\n"
                         "        return 0\n"
                         "    case .num(n):\n"
                         "        return i64(n)\n"
                         "    case .text(s):\n"
                         "        return len(s)\n"
                         "    }\n"
                         "}\n"
                         "fn main() void {\n"
                         "    vs := []V{.num(1), V.text(\"a\"), .list([]V{nothing})}\n"
                         "    g = .num(2)\n"
                         "    _ = f(vs[0]) + f(.none) + f(g)\n"
                         "}\n"),
              std::string{});

    const std::pair<std::string_view, std::string_view> errors[] = {
        {"fn f(v V) void {\n    switch v {\n    case .num(n):\n    }\n}\n", "does not handle variants .none, .text, .list"},
        {"fn f() void {\n    _ = V.num\n}\n", "carries a 'f64'; write `V.num(value)`"},
        {"fn f() void {\n    _ = V.none(1)\n}\n", "has no payload; write `V.none`"},
        {"fn f() void {\n    _ = V.num(\"x\")\n}\n", "cannot use 'str' as the payload of 'V.num'"},
        {"fn f() void {\n    _ = V.num(1, 2)\n}\n", "takes 1 payload, got 2"},
        {"fn f(v V) bool {\n    return v == .none\n}\n", "its values cannot be compared; use a switch"},
        {"fn f(v V) u8 {\n    return v.tag\n}\n", "enum 'V' has no method 'tag'"},
        {"fn f() V {\n    return {tag: 1}\n}\n", "is not a struct"},
        {"fn (v V) none() void {}\n", "method 'none' conflicts with variant of enum 'V'"},
        {"fn f(v V) void {\n    switch v {\n    case .none(x):\n    default:\n    }\n}\n", "has no payload to bind"},
        {"fn f(v V) void {\n    switch v {\n    case .num(a), .text(b):\n    default:\n    }\n}\n",
         "a case that binds a payload must list only that variant"},
        {"fn f(v V) void {\n    switch v {\n    case .num(1.5):\n    default:\n    }\n}\n", "write `.num` or `.num(name)`"},
        {"fn f(v V) void {\n    switch v {\n    case .text(t):\n        _ = t + 1\n    default:\n    }\n}\n",
         "got 'str' and 'i64'"},
        {"var m map[V]i64\n", "must be comparable"},
        {"fn f() void {\n    _ = V(1)\n}\n", "whose variants carry payloads"},
        {"type W enum u8 { a, b(i64) }\n", "cannot name a backing type"},
        {"type W enum { a, b(i64) = 3 }\n", "its variants cannot have values"},
        {"type W enum { a, b(W) }\n", "invalid recursive enum 'W'"},
        {"type W enum { a, b(S) }\ntype S struct { w [2]W }\n", "invalid recursive enum 'W'"},
        {"type W enum { a, b(void) }\n", "a variant cannot carry 'void'"},
    };
    for (const auto& [body, want] : errors) {
        const std::string got = enum_check(value + std::string(body));
        if (!got.contains(want)) {
            std::println(stderr, "FAIL payload enum diagnostic: want '{}' in:\n{}", want, got);
            ++g_failures;
        }
    }

    // A struct of the tag, then the most pointer words and scalar words of any payload.
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type P struct { x i64\n s str\n f fn() void\n b bool }\n"
            "type E enum { a, s(str), sl([]i64), p(P), any_of(any), arr([3]u8) }\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        if (sema) {
            const Type* e = sema->packages[0].named_enums.at("E");
            EXPECT_TRUE(e->is_payload_enum() && e->kind == TypeKind::Struct);
            // P: x scalar, s.ptr pointer, s.len scalar, f.fn scalar, f.env pointer, b scalar.
            EXPECT_EQ(sema_detail::payload_words(sema->packages[0].named_structs.at("P")),
                      (std::vector<bool>{false, true, false, false, true, false}));
            EXPECT_EQ(e->enum_info->ptr_slots, uint64_t{2});
            EXPECT_EQ(e->enum_info->scalar_slots, uint64_t{4});
            EXPECT_EQ(e->struct_info->fields.size(), size_t{7});
            EXPECT_TRUE(e->struct_info->fields[0].type == sema->types.u8_t());
        }
    }

    // Payload syntax and patterns format like calls.
    {
        const auto out = format_source(
            "type V enum {none,num( f64 )}\nfn f(v V) void {\nswitch v{case .num( n ):_=V.num( n )\ncase .none:}\n}\n");
        EXPECT_TRUE(out.has_value());
        if (out) {
            EXPECT_EQ(*out, std::string("type V enum {\n\tnone, num(f64)\n}\nfn f(v V) void {\n\tswitch v {\n"
                                        "\tcase .num(n):\n\t\t_ = V.num(n)\n\tcase .none:\n\t}\n}\n"));
        }
    }
}

void test_typechecker_valid_and_errors() {
    using namespace baf_lang;
    // Valid program + escape analysis check
    {
        DiagnosticEngine diag;
        std::string_view src =
            "pub fn add(a, b i64) i64 {\n"
            "    return a + b\n"
            "}\n"
            "fn make_ptr() *i64 {\n"
            "    x := i64(99)\n"
            "    return &x\n"
            "}\n"
            "fn map(value i64) i64 { return value + 1 }\n"
            "fn main() void {\n"
            "    s := make([]i64, 2, 4)\n"
            "    transform := map\n"
            "    s = append(s, transform(add(1, 2)))\n"
            "    m := map\n"
            "        [str]*i64{\"a\": make_ptr()}\n"
            "    v, ok := m[\"a\"]\n"
            "    _ = v\n"
            "    _ = ok\n"
            "    _ = cap(s)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
        EXPECT_EQ(sema->escaped_vars.size(), size_t{1});
    }

    // Bitwise and shift compound assignment: lexed as one token, integer only
    {
        DiagnosticEngine diag;
        Lexer lex("a &= b |= c ^= d <<= e >>= f << g >> h & i | j ^ k\n", diag);
        auto toks = lex.tokenize();
        const TokenKind want[] = {TokenKind::AmpAssign, TokenKind::PipeAssign, TokenKind::CaretAssign,
                                  TokenKind::ShlAssign, TokenKind::ShrAssign, TokenKind::Shl, TokenKind::Shr,
                                  TokenKind::Amp, TokenKind::Pipe, TokenKind::Caret};
        size_t next = 0;
        for (const auto& t : toks) {
            if (t.kind != TokenKind::Ident && t.kind != TokenKind::Semicolon && t.kind != TokenKind::Eof) {
                EXPECT_TRUE(next < std::size(want) && t.kind == want[next]);
                ++next;
            }
        }
        EXPECT_EQ(next, std::size(want));

        for (std::string_view op : {"&=", "|=", "^=", "<<=", ">>="}) {
            DiagnosticEngine d2;
            const std::string src = std::format("fn f() void {{\n    x := 1.5\n    x {} 2.0\n}}\n", op);
            Lexer l2(src, d2);
            auto t2 = l2.tokenize();
            Parser p2(t2, d2);
            auto file = p2.parse_file();
            EXPECT_TRUE(file.has_value());
            TypeChecker tc(d2);
            (void)tc.check(*file);
            EXPECT_TRUE(d2.format_all("ops.baf").contains(std::format("'{}' requires integer type", op)));
        }
    }

    // Type error: mismatched return type
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn bad() i64 {\n"
            "    return \"not an i64\"\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    // Local declarations use numeric defaults when context supplies no type.
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn check_int(value i64) void {}\n"
            "fn check_float(value f64) void {}\n"
            "fn check_unsigned(value u64) void {}\n"
            "fn check_byte(value u8) void {}\n"
            "fn main() void {\n"
            "    i := 0\n"
            "    f := 0.0\n"
            "    var negative = -1.5\n"
            "    const count = 2 * (3 + 1)\n"
            "    var size u64 = 4 + 1\n"
            "    size, fraction := 6, 4.5\n"
            "    wider := size + 1\n"
            "    letter := 'a'\n"
            "    check_int(i)\n"
            "    check_int(count)\n"
            "    check_float(f)\n"
            "    check_float(negative)\n"
            "    check_float(fraction)\n"
            "    check_unsigned(wider)\n"
            "    check_byte(letter)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (file) {
            TypeChecker tc(diag);
            EXPECT_TRUE(tc.check(*file).has_value());
            EXPECT_TRUE(!diag.has_errors());
        }
    }

    // Error: non-comparable map key (slice)
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn bad() void {\n"
            "    _ = make(map[[]i64]i64)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    // Error: break outside loop
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn bad() void {\n"
            "    break\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_runtime_gc_direct() {
    baf_rt_init();

    struct Node {
        int64_t val;
        Node* next;
    };
    const uint64_t ptr_offsets[] = {offsetof(Node, next)};
    const BafTypeDesc node_desc{"Node", sizeof(Node), 1, ptr_offsets, nullptr};

    struct Frame1 {
        BafGcFrame* prev;
        uint64_t root_count;
        void* roots[2];
    };
    int stack_dummy = 123;
    Frame1 frame{nullptr, 2, {nullptr, &stack_dummy}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    // Allocate a kept 5-node list
    Node* head = nullptr;
    for (int i = 0; i < 5; ++i) {
        auto* n = static_cast<Node*>(baf_gc_alloc(&node_desc));
        n->val = i;
        n->next = head;
        head = n;
        frame.roots[0] = head;
    }

    // Allocate unreachable cyclic pair
    auto* c1 = static_cast<Node*>(baf_gc_alloc(&node_desc));
    auto* c2 = static_cast<Node*>(baf_gc_alloc(&node_desc));
    c1->next = c2;
    c2->next = c1;

    uint64_t total_allocs = 0;
    uint64_t total_bytes = 0;
    baf_gc_allocation_totals(&total_allocs, &total_bytes);
    EXPECT_EQ(total_allocs, uint64_t{7});
    EXPECT_EQ(total_bytes, 7 * sizeof(Node));
    EXPECT_EQ(baf_gc_live_objects(), int64_t{7});
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{5});
    EXPECT_EQ(baf_gc_collections(), int64_t{1});

    // Verify threshold auto-collection
    baf_gc_set_threshold(1);
    for (int i = 0; i < 10; ++i) {
        (void)baf_gc_alloc(&node_desc);
    }
    EXPECT_TRUE(baf_gc_collections() > 1);
    frame.roots[0] = nullptr;
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{0});
    baf_gc_allocation_totals(&total_allocs, &total_bytes);
    EXPECT_EQ(total_allocs, uint64_t{17});
    EXPECT_EQ(total_bytes, 17 * sizeof(Node));

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    baf_rt_shutdown();
}

void test_runtime_slice_gc() {
    baf_rt_init();

    struct Box {
        int64_t v;
    };
    const BafTypeDesc box_desc{"Box", sizeof(Box), 0, nullptr, nullptr};
    const uint64_t ptr_offsets[] = {0};
    const BafTypeDesc ptr_desc{"*Box", sizeof(void*), 1, ptr_offsets, nullptr};

    struct Frame1 {
        BafGcFrame* prev;
        uint64_t root_count;
        void* roots[2];
    };
    Frame1 frame{nullptr, 2, {nullptr, nullptr}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    // Test slice interior pointer keeping backing array and elements alive
    BafSlice s;
    baf_slice_make_into(&ptr_desc, 0, 0, &s);
    for (int i = 0; i < 6; ++i) {
        auto* b = static_cast<Box*>(baf_gc_alloc(&box_desc));
        b->v = i * 10;
        frame.roots[0] = s.data;
        frame.roots[1] = b;
        baf_slice_append_into(&s, &ptr_desc, &b, &s);
    }
    // Create sub-slice starting at index 2 (interior pointer!)
    void* sub_ptr = static_cast<uint8_t*>(s.data) + 2 * sizeof(void*);
    frame.roots[0] = sub_ptr;
    frame.roots[1] = nullptr;
    baf_gc_collect();
    // 1 backing array + 6 Box elements = 7 live objects!
    EXPECT_EQ(baf_gc_live_objects(), int64_t{7});

    frame.roots[0] = nullptr;
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{0});

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    baf_rt_shutdown();
}

void test_runtime_memmove() {
    // Every size class and both directions of overlap.
    for (int64_t n = 0; n <= 150; ++n) {
        for (int64_t shift = -40; shift <= 40; ++shift) {
            uint8_t buffer[256];
            for (size_t i = 0; i < sizeof(buffer); ++i) {
                buffer[i] = static_cast<uint8_t>(i);
            }
            constexpr int64_t from = 50;
            baf_rt_memmove(buffer + from + shift, buffer + from, static_cast<uint64_t>(n));
            bool ok = true;
            for (int64_t i = 0; i < static_cast<int64_t>(sizeof(buffer)); ++i) {
                const int64_t offset = i - (from + shift);
                const int64_t expected = offset >= 0 && offset < n ? from + offset : i;
                ok = ok && buffer[i] == static_cast<uint8_t>(expected);
            }
            EXPECT_TRUE(ok);
        }
    }
}

void test_runtime_gc_large_allocations() {
    baf_rt_init();

    const BafTypeDesc byte_desc{"u8", 1, 0, nullptr, nullptr};
    constexpr int64_t size = 128 * 1024;
    auto* retained = static_cast<uint8_t*>(baf_gc_alloc_array(&byte_desc, size));
    retained[size - 1] = 42;
    struct {
        BafGcFrame* prev;
        uint64_t root_count;
        void* roots[1];
    } frame{nullptr, 1, {retained + size - 1}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    for (int i = 0; i < 64; ++i) {
        (void)baf_gc_alloc_array(&byte_desc, size);
    }
    EXPECT_TRUE(baf_gc_collections() > 0);
    EXPECT_EQ(retained[size - 1], uint8_t{42});
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{1});

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    baf_rt_shutdown();
}

void test_ir_emission() {
    using namespace baf_lang;
    std::string_view src =
        "extern fn baf_rt_print_i64(v i64) void\n"
        "fn main() void {\n"
        "    baf_rt_print_i64(123)\n"
        "}\n";
    auto ir = compile_source_to_ir(src, "test.baf", BuildProfile::Debug);
    EXPECT_TRUE(ir.has_value());
    EXPECT_TRUE(ir->find("baf_fn_p0_main") != std::string::npos);
    EXPECT_TRUE(ir->find("baf_rt_init") != std::string::npos);
}

void test_interface_decls() {
    using namespace baf_lang;
    // Valid interface declarations with explicit return types (including void)
    {
        DiagnosticEngine diag;
        std::string_view src =
            "pub type Reader interface {\n"
            "    read(buf []u8) i64\n"
            "}\n"
            "pub type Closer interface {\n"
            "    close() void\n"
            "}\n"
            "pub type Empty interface {\n"
            "    ping() void\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        EXPECT_EQ(file->decls.size(), size_t{3});
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
        EXPECT_TRUE(sema->packages[0].named_interfaces.contains("Reader"));
        EXPECT_TRUE(sema->packages[0].named_interfaces.contains("Closer"));
        EXPECT_TRUE(sema->packages[0].named_interfaces.contains("Empty"));
    }

    // Error: duplicate method in interface
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type Bad interface {\n"
            "    foo() i64\n"
            "    foo() i64\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    // Error: void parameter in interface method
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type Bad interface {\n"
            "    foo(x void) void\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_builtin_type_set() {
    using namespace baf_lang;
    // Accepted primitives: str, i8-i64, u8-u64, f32, f64, bool
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn ok(s str, b bool, a i8, c i16, d i32, e i64, f u8, g u16, h u32, i u64, j f32, k f64) void {\n"
            "    _ = s\n"
            "    _ = b\n"
            "    _ = a\n"
            "    _ = c\n"
            "    _ = d\n"
            "    _ = e\n"
            "    _ = f\n"
            "    _ = g\n"
            "    _ = h\n"
            "    _ = i\n"
            "    _ = j\n"
            "    _ = k\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
    }

    // Rejected legacy/unsized types: int, uint, byte, string
    for (std::string_view bad_ty : {"int", "uint", "byte", "string"}) {
        DiagnosticEngine diag;
        std::string src = std::format("fn bad(x {}) void {{ _ = x }}\n", bad_ty);
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_user_variadic_functions() {
    using namespace baf_lang;
    const auto parse = [](std::string_view src, DiagnosticEngine& diag) {
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        return parser.parse_file();
    };
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn sum(base i64, xs ...i64) i64 { return base + len(xs) }\n"
            "fn main() void {\n"
            "    _ = sum(1)\n"
            "    _ = sum(1, 2, 3)\n"
            "    nums := []i64{2, 3}\n"
            "    _ = sum(1, ...nums)\n"
            "    f := sum\n"
            "    _ = f(1, 2)\n"
            "    g := (xs ...str) => len(xs)\n"
            "    _ = g(\"a\", \"b\")\n"
            "}\n";
        auto file = parse(src, diag);
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
        const auto* sum = std::get_if<FuncDecl>(&file->decls[0].node);
        const FuncSig& sig = sema->func_sigs.at(sum);
        EXPECT_TRUE(sig.is_variadic);
        EXPECT_TRUE(sig.params[1]->is_slice());
        EXPECT_EQ(sema->types.func_of(sig.params, sig.return_type, true)->name, std::string("fn(i64, ...i64) i64"));

        // Each call passes the variadic arguments as one slice: nil, a literal, or the spread slice.
        const auto* main = std::get_if<FuncDecl>(&file->decls[1].node);
        std::vector<const CallExpr*> calls;
        for (const auto& stmt : main->body->stmts) {
            if (const auto* assign = std::get_if<AssignStmt>(&stmt->node)) {
                if (const auto* call = std::get_if<CallExpr>(&assign->value->node)) {
                    calls.push_back(call);
                }
            }
        }
        EXPECT_EQ(calls.size(), size_t{5});
        EXPECT_TRUE(calls[0]->packed && std::holds_alternative<NilExpr>(calls[0]->args[1]->node));
        EXPECT_TRUE(calls[1]->packed && calls[1]->args.size() == 2);
        EXPECT_EQ(std::get<SliceLitExpr>(calls[1]->args[1]->node).elems.size(), size_t{2});
        EXPECT_TRUE(!calls[2]->packed && calls[2]->spread);
        EXPECT_TRUE(calls[3]->packed && calls[4]->packed);
    }

    const char* bad_sema_cases[] = {
        "fn sum(xs ...i64) i64 { return 0 }\nfn main() void { _ = sum(\"a\") }\n",
        "fn sum(a i64, xs ...i64) i64 { return 0 }\nfn main() void { _ = sum() }\n",
        "fn sum(xs ...i64) i64 { return 0 }\nfn main() void { n := []i64{}; _ = sum(1, ...n) }\n",
        "fn sum(xs ...i64) i64 { return 0 }\nfn main() void { n := []str{}; _ = sum(...n) }\n",
        "fn plain(xs []i64) i64 { return 0 }\nfn main() void { n := []i64{}; _ = plain(...n) }\n",
        "fn main() void { n := []i64{}; _ = len(...n) }\n",
        "fn sum(xs ...i64) i64 { return 0 }\nfn main() void { var f fn([]i64) i64 = sum; _ = f }\n",
        "type I interface { f(xs ...i64) void }\ntype S struct {}\nfn (s S) f(xs []i64) void {}\n"
        "fn main() void { var i I = S{}; _ = i }\n",
        "fn first<T>(a T, xs ...T) T { return a }\nfn main() void { _ = first(1, \"a\") }\n",
        "fn main() void { s := []i64{}; s = append(s, 1, ...s) }\n",
        "fn main() void { s := []i64{}; t := []str{}; s = append(s, ...t) }\n",
        "fn main() void { x := 1; _ = grow(x, 1) }\n",
        "fn main() void { s := []i64{}; s = grow(s, \"a\") }\n",
        "fn main() void { s := []i64{}; s = grow(s) }\n",
        "fn main() void { m := map[i64]i64{}; _ = grow(m, 1) }\n",
        "fn main() void { s := []i64{}; shrink(s) }\n",
        "fn main() void { m := map[i64]i64{}; shrink(m, 1) }\n",
    };
    for (const char* src : bad_sema_cases) {
        DiagnosticEngine diag;
        auto file = parse(src, diag);
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    const char* bad_parse_cases[] = {
        "fn main() void { f(...xs, 1) }\n",
        "fn main() void { f(xs...) }\n",
        "fn main() void { g := (xs ...i64, y i64) => y }\n",
        "fn main() void { var f fn(...i64, i64) void }\n",
    };
    for (const char* src : bad_parse_cases) {
        DiagnosticEngine diag;
        auto file = parse(src, diag);
        EXPECT_TRUE(!file.has_value() || diag.has_errors());
    }
}

void test_intrinsic_and_variadic_any() {
    using namespace baf_lang;
    // Valid intrinsic declaration in package fmt
    {
        DiagnosticEngine diag;
        std::string_view src = "pub intrinsic fn printf(format str, args ...any) void\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());

        bool saw_intrinsic = false;
        bool saw_ellipsis = false;
        for (const auto& t : toks) {
            if (t.kind == TokenKind::KwIntrinsic) saw_intrinsic = true;
            if (t.kind == TokenKind::Ellipsis) saw_ellipsis = true;
        }
        EXPECT_TRUE(saw_intrinsic);
        EXPECT_TRUE(saw_ellipsis);

        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        EXPECT_EQ(file->decls.size(), size_t{1});
        const auto* fn = std::get_if<FuncDecl>(&file->decls[0].node);
        EXPECT_TRUE(fn != nullptr);
        EXPECT_TRUE(fn->is_public);
        EXPECT_TRUE(fn->is_intrinsic);
        EXPECT_TRUE(!fn->is_extern);
        EXPECT_EQ(fn->params.size(), size_t{2});
        EXPECT_TRUE(!fn->params[0].is_variadic);
        EXPECT_TRUE(fn->params[1].is_variadic);
        EXPECT_TRUE(fn->body == nullptr);

        TypeChecker tc(diag);
        auto sema = tc.check(*file, "fmt");
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
        const FuncSig& sig = sema->func_sigs.at(fn);
        EXPECT_TRUE(sig.is_intrinsic);
        EXPECT_TRUE(sig.is_variadic);
    }

    // Parse-level rejections
    const char* bad_parse_cases[] = {
        "pub intrinsic fn foo() void {}\n",
        "pub intrinsic fn (x i64) foo() void\n",
        "pub extern intrinsic fn foo() void\n",
        "pub intrinsic fn foo(a ...any, b i64) void\n",
        "pub intrinsic fn foo(a, b ...any) void\n",
        "pub extern fn foo<T>() void\n",
    };
    for (const char* src : bad_parse_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(!file.has_value() || diag.has_errors());
    }

    // Sema-level rejections
    const struct {
        std::string_view source;
        std::string_view std_package_path{};
    } bad_sema_cases[] = {
        {"pub intrinsic fn bogus() void\n"},
        {"pub intrinsic fn printf(format str) void\n", "fmt"},
        {"pub intrinsic fn printf(format str, args ...any) void\nfn f(xs []i64) void { printf(\"\", ...xs) }\n", "fmt"},
        {"pub intrinsic fn printf(format str, args ...any) void\nfn f(xs []any) void { printf(\"\", 1, ...xs) }\n",
         "fmt"},
        {"extern fn foo(args ...i64) void\n"},
        {"fn main() void { _ = map[any]i64{} }\n"},
        {"fn main() void { value, ok := unbox<void>(nil); _ = value; _ = ok }\n"},
        {"pub intrinsic fn syscall1(num i64, a1 i64) i64\n", "sys"},
        {"pub intrinsic fn str_data_addr(s []u8) u64\n", "sys"},
        {"pub intrinsic fn slice_data_addr(s []i64) u64\n", "sys"},
        {"pub intrinsic fn size_of<T>() i64\n"},
        {"pub intrinsic fn bogus<T>() i64\n", "unsafe"},
        {"pub intrinsic fn size_of<T>() u8\nfn main() void { _ = size_of<i64>() }\n", "unsafe"},
        {"pub intrinsic fn bogus<T>(ptr *T) T\n", "atomic"},
        {"pub intrinsic fn fence() void\n", "atomic"},
        {"pub intrinsic fn load(ptr *i64, order i64) i64\n", "atomic"},
        {"pub intrinsic fn load<T>(ptr *T) T\nfn f(p *i64) i64 { return load(p) }\n", "atomic"},
    };
    for (const auto& [source, std_package_path] : bad_sema_cases) {
        DiagnosticEngine diag;
        Lexer lex(source, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        TypeChecker tc(diag);
        auto sema = tc.check(*file, std_package_path);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    // Valid sys intrinsic declarations
    {
        DiagnosticEngine diag;
        std::string_view src =
            "pub intrinsic fn syscall1(num i64, a1 u64) i64\n"
            "pub intrinsic fn syscall3(num i64, a1 u64, a2 u64, a3 u64) i64\n"
            "pub intrinsic fn syscall6(num i64, a1 u64, a2 u64, a3 u64, a4 u64, a5 u64, a6 u64) i64\n"
            "pub intrinsic fn str_data_addr(s str) u64\n"
            "pub intrinsic fn slice_data_addr(s []u8) u64\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        TypeChecker tc(diag);
        auto sema = tc.check(*file, "sys");
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
    }

    // Valid 'any' equality and switch comparisons
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn f(x any, y any) bool {\n"
            "    switch x {\n"
            "    case nil:\n"
            "        return y == nil\n"
            "    case 42:\n"
            "        return x == y\n"
            "    default:\n"
            "        return x != y\n"
            "    }\n"
            "}\n"
            "fn main() void { _ = f(any(42), any(42)) }\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(sema.has_value());
        EXPECT_TRUE(!diag.has_errors());
    }
}

void test_new_language_features() {
    using namespace baf_lang;

    // 1. Valid parsing, sema, and IR emission for all 5 features together
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type Box<T> struct {\n"
            "    val T\n"
            "}\n"
            "fn (b *Box<T>) get() T {\n"
            "    return b.val\n"
            "}\n"
            "fn (b *Box<T>) transform<U>(f fn(T) U) Box<U> {\n"
            "    return Box<U>{val: f(b.val)}\n"
            "}\n"
            "fn swap<A, B>(a A, b B) (B, A) {\n"
            "    return b, a\n"
            "}\n"
            "fn forward_swap() (str, i64) {\n"
            "    return swap<i64, str>(7, \"hi\")\n"
            "}\n"
            "fn classify(n i64) i64 {\n"
            "    switch n {\n"
            "    case 0, 1:\n"
            "        return 10\n"
            "    default:\n"
            "        return 20\n"
            "    }\n"
            "}\n"
            "fn make_adder(base i64) fn(i64) i64 {\n"
            "    acc := base\n"
            "    return x => {\n"
            "        acc += x\n"
            "        return acc\n"
            "    }\n"
            "}\n"
            "fn noop() void {}\n"
            "fn main() void {\n"
            "    var nested Box<Box<i64>>\n"
            "    _ = nested\n"
            "    b := Box<i64>{val: 5}\n"
            "    defer noop()\n"
            "    s, n := forward_swap()\n"
            "    _ = s\n"
            "    _ = n\n"
            "    x, y := i64(1), i64(2)\n"
            "    x, y = y, x\n"
            "    f := make_adder(x)\n"
            "    _ = f(y)\n"
            "    m := b.get\n"
            "    _ = m()\n"
            "    mapped := b.transform<str>(v => \"ok\")\n"
            "    _ = mapped\n"
            "    _ = classify(1)\n"
            "    var nil_fn fn(i64) i64 = nil\n"
            "    _ = (nil_fn == nil)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file.has_value()) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
            if (sema.has_value()) {
                LLVMCodegen cg(diag, BuildProfile::Debug);
                auto ir = cg.emit_ir(*file, *sema, "features_test");
                EXPECT_TRUE(ir.has_value());
                EXPECT_TRUE(!diag.has_errors());
            }
        }
    }

    // 2. Parse rejection cases
    const char* bad_parse_cases[] = {
        // Tuple type in var decl
        "fn main() void { var x (i64, i64) }\n",
        // Legacy fn(...) { ... } closure literal syntax
        "fn main() void { f := fn(x i64) i64 { return x }; _ = f }\n",
        "fn main() void { f := fn(v u64) void { _ = v }; _ = f }\n",
        // Omitted return type on declarations and fn types
        "fn missing_ret() {}\n",
        "extern fn missing_ext()\n",
        "pub intrinsic fn missing_int()\n",
        "type MissingIface interface { m() }\n",
        "fn missing_fn_type(cb fn()) void {}\n",
        "fn empty_tuple_ret() () {}\n",
    };
    for (const char* src : bad_parse_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(!file.has_value() || diag.has_errors());
    }

    // 3. Sema rejection cases for all 5 features
    const char* bad_cases[] = {
        // fn == fn is disallowed (only fn == nil)
        "fn f() void {}\nfn main() void { a := f; b := f; _ = (a == b) }\n",
        // Multi-return in single-value context
        "fn pair() (i64, i64) { return 1, 2 }\nfn main() void { x := pair(); _ = x }\n",
        // Defer on non-call
        "fn main() void { defer 42 }\n",
        // Defer on value-only builtin
        "fn main() void { xs := []i64{1}; defer len(xs) }\n",
        // Duplicate default in switch
        "fn main() void { switch 1 { default: default: } }\n",
        // Switch without default does not definitely return
        "fn f(x i64) i64 { switch x { case 1: return 1 } }\nfn main() void {}\n",
        // Switch with break inside case does not definitely return
        "fn f(x i64) i64 { switch x { case 1: break; default: return 2 } }\nfn main() void {}\n",
        // comparable constraint violation
        "type Set<K comparable> struct { dummy i64 }\nfn main() void { var s Set<[]i64>; _ = s }\n",
        // Uninferred generic without explicit type args
        "fn make_zero<T>() T { var z T; return z }\nfn main() void { _ = make_zero() }\n",
        // Untyped closure parameter without contextual hint
        "fn main() void { f := x => x + 1; _ = f }\n",
        // Untyped closure returning nil without contextual hint
        "fn main() void { f := (x i64) => nil; _ = f }\n",
        // Mismatched explicit closure return type
        "fn main() void { f := (x i64) str => x + 1; _ = f }\n",
    };
    for (const char* src : bad_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (!file) continue;
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_arrow_closures() {
    using namespace baf_lang;

    // 1. Lexer: => tokenizes as FatArrow and does not trigger ASI
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn main() void {\n"
            "    f := (x i64) =>\n"
            "        x + 1\n"
            "    _ = f\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        bool saw_arrow = false;
        bool asi_after_arrow = false;
        for (size_t i = 0; i < toks.size(); ++i) {
            if (toks[i].kind == TokenKind::FatArrow) {
                saw_arrow = true;
                if (i + 1 < toks.size() && toks[i + 1].kind == TokenKind::Semicolon) {
                    asi_after_arrow = true;
                }
            }
        }
        EXPECT_TRUE(saw_arrow);
        EXPECT_TRUE(!asi_after_arrow);
    }

    // 2. Parser disambiguation: parenthesized arithmetic & multi-return vs arrow closures
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn pair_ret(a, b i64) (i64, fn(i64) i64) {\n"
            "    return (a), x => x + b\n"
            "}\n"
            "fn main() void {\n"
            "    a := i64(2)\n"
            "    b := i64(3)\n"
            "    x := (a) + (b)\n"
            "    y := (a) * (b)\n"
            "    z := (a) * b\n"
            "    _, f := pair_ret(x, y + z)\n"
            "    _ = f(1)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
        }
    }

    // 3. Full arrow forms, generic two-pass inference (including chained pipe), currying, and inferred blocks
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn op<K, V>(key K, values fn(K) V, f fn(V) void) void {\n"
            "    v := values(key)\n"
            "    f(v)\n"
            "}\n"
            "fn map_slice<T, U>(items []T, f fn(T) U) []U {\n"
            "    out := make([]U, 0, len(items))\n"
            "    for _, it := range items {\n"
            "        out = append(out, f(it))\n"
            "    }\n"
            "    return out\n"
            "}\n"
            "fn pipe<A, B, C>(x A, f fn(A) B, g fn(B) C) C {\n"
            "    return g(f(x))\n"
            "}\n"
            "fn consume(u u64) void {}\n"
            "fn apply(a, b u64, f fn(a, b u64) u64) u64 { return f(a, b) }\n"
            "fn main() void {\n"
            "    values := (key str) => u64(len(key))\n"
            "    op(\"foo\", values, v => consume(v))\n"
            "    op(\"foo\", values, (v) => consume(v))\n"
            "    op(\"foo\", values, (v u64) => { consume(v) })\n"
            "    nums := []i64{1, 2, 3}\n"
            "    doubled := map_slice(nums, x => x * 2)\n"
            "    _ = doubled\n"
            "    chained := pipe(10, x => x + 1, y => y * 2)\n"
            "    _ = chained\n"
            "    curry := (a i64) => (b i64) => a + b\n"
            "    _ = curry(1)(2)\n"
            "    zero := () => 42\n"
            "    _ = zero()\n"
            "    var result u64 = apply(2, 4, (a, b) => a + b)\n"
            "    result = apply(2, 4, (a, b) => 2 + 4)\n"
            "    result = apply(2, 4, (a, b) => { return (2 + 4) * a })\n"
            "    result, typed := 2 + 4, u64(3) + 1\n"
            "    _ = result + typed\n"
            "    nested_block := () => { return (x i64) => x }\n"
            "    _ = nested_block()(1)\n"
            "    blk := (x i64) => {\n"
            "        if x > 0 {\n"
            "            return x\n"
            "        }\n"
            "        return 0\n"
            "    }\n"
            "    _ = blk(5)\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
            if (sema) {
                LLVMCodegen cg(diag, BuildProfile::Debug);
                auto ir = cg.emit_ir(*file, *sema, "arrow_closures_test");
                EXPECT_TRUE(ir.has_value());
                EXPECT_TRUE(!diag.has_errors());
            }
        }
    }
}

void test_builtin_error_and_panic() {
    using namespace baf_lang;

    // 1. Builtin error type + user fn named `error` + builtin panic (including definitely_returns)
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type MyErr struct { msg str }\n"
            "pub fn (e *MyErr) error() str { return e.msg }\n"
            "fn error(code i64) i64 { return code + 1 }\n"
            "fn fail_if(bad bool) error {\n"
            "    if bad {\n"
            "        e := new(MyErr)\n"
            "        e.msg = \"bad\"\n"
            "        return e\n"
            "    }\n"
            "    return nil\n"
            "}\n"
            "fn must_pos(x i64) i64 {\n"
            "    switch {\n"
            "    case x > 0:\n"
            "        return x\n"
            "    default:\n"
            "        panic(\"non-positive\")\n"
            "    }\n"
            "}\n"
            "fn main() void {\n"
            "    var e error = fail_if(false)\n"
            "    _ = (e == nil)\n"
            "    _ = error(41)\n"
            "    _ = must_pos(1)\n"
            "    if false {\n"
            "        panic(42)\n"
            "        panic(true)\n"
            "        panic(nil)\n"
            "        panic(e)\n"
            "    }\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
            if (sema) {
                LLVMCodegen cg(diag, BuildProfile::Debug);
                auto ir = cg.emit_ir(*file, *sema, "error_panic_test");
                EXPECT_TRUE(ir.has_value());
                EXPECT_TRUE(!diag.has_errors());
                EXPECT_TRUE(ir->find("baf_rt_panic_str") != std::string::npos);
                EXPECT_TRUE(ir->find("baf_rt_panic_arg") != std::string::npos);
            }
        }
    }

    // 2. Reject invalid panic calls and shadowing builtin `error`
    const char* bad_cases[] = {
        "fn main() void { panic() }\n",
        "fn main() void { panic(\"a\", \"b\") }\n",
        "type Plain struct { x i64 }\nfn main() void { panic(Plain{x: 1}) }\n",
        "type error struct { x i64 }\nfn main() void {}\n",
        "type error interface { f() void }\nfn main() void {}\n",
    };
    for (const char* src : bad_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (!file) continue;
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_try_and_or() {
    using namespace baf_lang;

    // 1. Valid try, catch ({...}, err {...}, _ {...}), and or (bool, map lookup, ptr, panic, if header)
    {
        DiagnosticEngine diag;
        std::string_view src =
            "type MyErr struct { msg str }\n"
            "pub fn (e *MyErr) error() str { return e.msg }\n"
            "fn new_err(s str) error { e := new(MyErr); e.msg = s; return e }\n"
            "fn get_num(x i64) (i64, error) {\n"
            "    if x < 0 { return 0, new_err(\"neg\") }\n"
            "    return x * 2, nil\n"
            "}\n"
            "fn get_pair(x i64) (i64, bool, error) {\n"
            "    if x == 0 { return 0, false, new_err(\"zero\") }\n"
            "    return x, x > 10, nil\n"
            "}\n"
            "fn check_only(ok bool) error {\n"
            "    if !ok { return new_err(\"fail\") }\n"
            "    return nil\n"
            "}\n"
            "fn lookup(k str) (i64, bool) {\n"
            "    if k == \"a\" { return 7, true }\n"
            "    return 0, false\n"
            "}\n"
            "fn maybe_ptr(ok bool) *MyErr {\n"
            "    if !ok { return nil }\n"
            "    return new(MyErr)\n"
            "}\n"
            "fn sum_two(a i64, b i64) (i64, error) {\n"
            "    return try get_num(a) + try get_num(b), nil\n"
            "}\n"
            "fn forward_void(flag bool) error {\n"
            "    defer get_num(1)\n"
            "    try check_only(flag)\n"
            "    n, big := try get_pair(5)\n"
            "    _ = n\n"
            "    _ = big\n"
            "    return nil\n"
            "}\n"
            "fn pair_gen<T>(v T, ok bool) (T, bool) { return v, ok }\n"
            "fn id_or<T>(v T, ok bool, fb T) T {\n"
            "    return pair_gen<T>(v, ok) or fb\n"
            "}\n"
            "fn main() void {\n"
            "    fallback := false\n"
            "    if !fallback {\n"
            "        _ = lookup(\"missing\") or 0\n"
            "    }\n"
            "    _ = lookup(\"a\") or 99\n"
            "    _ = lookup(\"a\") or panic(\"boom\")\n"
            "    _ = maybe_ptr(true) or new(MyErr)\n"
            "    _ = maybe_ptr(false) or nil\n"
            "    _ = maybe_ptr(true) or { return }\n"
            "    _ = maybe_ptr(true) or panic(\"nil ptr\")\n"
            "    check_only(true) catch {}\n"
            "    check_only(false) catch e { _ = e.error() }\n"
            "    check_only(false) catch _ {}\n"
            "    for i := i64(0); i < 3; i++ {\n"
            "        _ = get_num(i - 1) catch { continue }\n"
            "        _ = get_num(i) catch custom {\n"
            "            _ = custom.error()\n"
            "            break\n"
            "        }\n"
            "    }\n"
            "    _ = sum_two(1, 2) catch { return }\n"
            "    _ = forward_void(true)\n"
            "    _ = id_or<i64>(5, true, 0)\n"
            "    fn_val := (x i64) (i64, bool) => { return x, x > 0 }\n"
            "    _ = fn_val(1) or 0\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
            if (sema) {
                LLVMCodegen cg(diag, BuildProfile::Debug);
                auto ir = cg.emit_ir(*file, *sema, "try_or_test");
                EXPECT_TRUE(ir.has_value());
                EXPECT_TRUE(!diag.has_errors());
            }
        }
    }

    // 2. Reject invalid parse forms for catch / removed or |e|
    const char* bad_parse_cases[] = {
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() catch 0 }\n",
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() catch e }\n",
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() or |e| { return } }\n",
    };
    for (const char* src : bad_parse_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(!file.has_value());
        EXPECT_TRUE(diag.has_errors());
    }

    // 3. Reject invalid try / catch / or programs in sema
    const char* bad_cases[] = {
        // try in non-error function
        "fn f() error { return nil }\nfn main() void { try f() }\n",
        // try on non-error type
        "fn f() (i64, bool) { return 1, true }\nfn g() error { _ = try f(); return nil }\nfn main() void {}\n",
        // try on i64
        "fn g() error { _ = try 42; return nil }\nfn main() void {}\n",
        // or on i64
        "fn main() void { _ = 42 or 0 }\n",
        // or on untyped nil
        "fn main() void { _ = nil or nil }\n",
        // or on error or (T, error)
        "fn f() error { return nil }\nfn main() void { f() or {} }\n",
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() or 0 }\n",
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() or { return } }\n",
        // catch ignoring error does NOT inject magic err
        "fn f() error { return nil }\nfn main() void { f() catch { _ = err } }\n",
        // catch on (T, bool), map lookup, or pointer
        "fn f() (i64, bool) { return 1, false }\nfn main() void { _ = f() catch { return } }\n",
        "fn main() void { m := map[str]i64{}; _ = m[\"k\"] catch { return } }\n",
        "type B struct { v i64 }\nfn f() *B { return nil }\nfn main() void { _ = f() catch { return } }\n",
        // non-diverging catch block on non-void (T, error)
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() catch err { _ = err } }\n",
        // non-diverging or block on non-void *T
        "type B struct { v i64 }\nfn f() *B { return nil }\nfn main() void { _ = f() or { x := 1; _ = x } }\n",
        // non-diverging catch block with switch break (break exits switch, not catch block)
        "fn f() (i64, error) { return 1, nil }\nfn main() void { _ = f() catch { switch 1 { case 1: break; default: return } } }\n",
        // non-panic expression fallback on void bool
        "fn main() void { true or 1 }\n",
        // fallback type mismatch
        "fn f() (i64, bool) { return 1, false }\nfn main() void { _ = f() or \"bad\" }\n",
        "type B struct { v i64 }\nfn f() *B { return nil }\nfn main() void { _ = f() or \"bad\" }\n",
    };
    for (const char* src : bad_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (!file) continue;
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_demand_driven_codegen() {
    using namespace baf_lang;

    // 1. Entrypoint program: unused functions/methods are omitted while reachable ones are emitted.
    {
        std::string_view src =
            "type Greeter interface {\n"
            "    greet() i64\n"
            "}\n"
            "type Box struct {\n"
            "    v i64\n"
            "}\n"
            "pub fn (b Box) greet() i64 { return b.v }\n"
            "pub fn (b Box) unused_method() i64 { return b.v + 1 }\n"
            "pub fn (b Box) bound_target() i64 { return b.v + 2 }\n"
            "fn unused_fn() i64 { return 999 }\n"
            "fn direct_fn() i64 { return 1 }\n"
            "fn fn_val_target() i64 { return 2 }\n"
            "fn defer_target() void {}\n"
            "fn global_init_target() i64 { return 3 }\n"
            "var g_cb fn() i64 = global_init_target\n"
            "fn main() void {\n"
            "    _ = direct_fn()\n"
            "    f := fn_val_target\n"
            "    _ = f()\n"
            "    b := Box{v: 4}\n"
            "    var g Greeter = b\n"
            "    _ = g.greet()\n"
            "    bm := b.bound_target\n"
            "    _ = bm()\n"
            "    defer defer_target()\n"
            "    _ = g_cb()\n"
            "}\n";
        auto ir = compile_source_to_ir(src, "demand_main.baf", BuildProfile::Debug);
        EXPECT_TRUE(ir.has_value());
        if (ir.has_value()) {
            EXPECT_TRUE(ir->find("unused_fn") == std::string::npos);
            EXPECT_TRUE(ir->find("unused_method") == std::string::npos);
            EXPECT_TRUE(ir->find("baf_fn_p0_main") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_fn_p0_direct_fn") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_fn_p0_fn_val_target") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_m_p0_Box_greet") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_m_p0_Box_bound_target") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_fn_p0_defer_target") != std::string::npos);
            EXPECT_TRUE(ir->find("baf_fn_p0_global_init_target") != std::string::npos);
        }
    }

    // 2. Library package without main or tests: still emits all declared functions for IR inspection.
    {
        std::string_view src =
            "pub fn lib_helper(x i64) i64 { return x + 1 }\n";
        auto ir = compile_source_to_ir(src, "demand_lib.baf", BuildProfile::Debug);
        EXPECT_TRUE(ir.has_value());
        if (ir.has_value()) {
            EXPECT_TRUE(ir->find("baf_fn_p0_lib_helper") != std::string::npos);
        }
    }
}

void test_gc_frame_sinking() {
    using namespace baf_lang;
    std::string_view src =
        "type Box struct {\n"
        "    state i32\n"
        "}\n"
        "extern fn baf_task_can_spin() bool\n"
        "extern fn baf_task_sem_acquire(b *Box, lifo bool) void\n"
        "var g_box Box\n"
        "fn main() void {\n"
        "    b := &g_box\n"
        "    if baf_task_can_spin() {\n"
        "        return\n"
        "    }\n"
        "    baf_task_sem_acquire(b, false)\n"
        "}\n";
    auto ir = compile_source_to_ir(src, "gc_sink.baf", BuildProfile::Optimized);
    EXPECT_TRUE(ir.has_value());
    if (ir.has_value()) {
        size_t call_pos = ir->find("call i1 @baf_task_can_spin");
        size_t slow_pos = ir->find("call void @baf_task_sem_acquire");
        size_t top_pos = ir->find("store ptr %gc.frame, ptr @baf_gc_top");
        EXPECT_TRUE(call_pos != std::string::npos);
        EXPECT_TRUE(slow_pos != std::string::npos);
        EXPECT_TRUE(top_pos != std::string::npos);
        // The shadow stack root must only be pushed after the fast-path check fails.
        EXPECT_TRUE(call_pos < top_pos);
        EXPECT_TRUE(top_pos < slow_pos);
    }
}

// Returns the text of one function from an IR dump, or an empty string. The
// optimizer may have inlined it into the wrapper for its function value.
std::string_view ir_function(std::string_view ir, std::string_view name) {
    const std::string marker = std::format("@{}(", name);
    const std::string wrapper = std::format("@__baf_fnwrap_{}_", name);
    const bool inlined = !ir.contains(marker);
    for (size_t start = ir.find("\ndefine "); start != std::string_view::npos; start = ir.find("\ndefine ", start + 1)) {
        const std::string_view header = ir.substr(start + 1, ir.find('\n', start + 1) - start);
        if (header.contains(inlined ? wrapper : marker)) {
            return ir.substr(start, ir.find("\n}", start) - start);
        }
    }
    return {};
}

void test_array_slice_promotion() {
    using namespace baf_lang;
    constexpr std::string_view source =
        "type Holder struct {\n    s []u8\n}\n"
        "fn sum(s []u8) i64 {\n"
        "    t := i64(0)\n"
        "    for _, b := range s {\n        t += i64(b)\n    }\n"
        "    return t\n"
        "}\n"
        // Promoted: the slices never leave the call.
        "fn reassigned(n i64) i64 {\n"
        "    var a [32]u8\n    a[1] = 3\n"
        "    s := a[:]\n    s = s[:n]\n"
        "    return sum(s)\n"
        "}\n"
        "fn either(flag bool, n i64) i64 {\n"
        "    var a [16]u8\n    var b [16]u8\n"
        "    s := a[:]\n"
        "    if flag {\n        s = b[:]\n    }\n"
        "    if n > 16 {\n        s = make([]u8, n)\n    }\n"
        "    return sum(s)\n"
        "}\n"
        "fn per_iteration() i64 {\n"
        "    t := i64(0)\n"
        "    for i := 0; i < 3; i++ {\n"
        "        var a [8]u8\n        a[0] = u8(i)\n        t += sum(a[:])\n"
        "    }\n"
        "    return t\n"
        "}\n"
        // Kept on the heap: each slice outlives the array's scope.
        "fn carried() i64 {\n"
        "    var previous []u8\n    t := i64(0)\n"
        "    for i := 0; i < 3; i++ {\n"
        "        var a [8]u8\n        a[0] = u8(i)\n"
        "        if previous != nil {\n            t += i64(previous[0])\n        }\n"
        "        previous = a[:]\n"
        "    }\n"
        "    return t\n"
        "}\n"
        "fn returned() []u8 {\n    var a [8]u8\n    return a[:]\n}\n"
        "fn stored(h *Holder) void {\n    var a [8]u8\n    h.s = a[:]\n}\n"
        // Passing the functions to outside code keeps the optimizer from dropping them.
        "extern fn keep_n(f fn(i64) i64) void\n"
        "extern fn keep_flag(f fn(bool, i64) i64) void\n"
        "extern fn keep_0(f fn() i64) void\n"
        "extern fn keep_slice(f fn() []u8) void\n"
        "extern fn keep_holder(f fn(*Holder) void) void\n"
        "fn main() void {\n"
        "    keep_n(reassigned)\n    keep_flag(either)\n    keep_0(per_iteration)\n"
        "    keep_0(carried)\n    keep_slice(returned)\n    keep_holder(stored)\n"
        "}\n";
    const auto ir = compile_source_to_ir(source, "arrays.baf", BuildProfile::Optimized, "arrays");
    EXPECT_TRUE(ir.has_value());
    if (!ir) return;
    for (std::string_view name : {"baf_fn_p0_reassigned", "baf_fn_p0_per_iteration"}) {
        const std::string_view fn = ir_function(*ir, name);
        EXPECT_TRUE(!fn.empty());
        EXPECT_TRUE(!fn.contains("baf_gc_alloc"));
    }
    // Only the make remains.
    const std::string_view either = ir_function(*ir, "baf_fn_p0_either");
    EXPECT_TRUE(!either.contains("tdesc_[16]u8"));
    for (std::string_view name : {"baf_fn_p0_carried", "baf_fn_p0_returned", "baf_fn_p0_stored"}) {
        const std::string_view fn = ir_function(*ir, name);
        EXPECT_TRUE(!fn.empty());
        EXPECT_TRUE(fn.contains("tdesc_[8]u8"));
    }
}

void test_mem_intrinsic_promotion() {
    using namespace baf_lang;
    // Zeroing a large local, copying it whole and copy() lower to memset and
    // memmove, which must not keep the local on the heap.
    constexpr std::string_view source =
        "type State struct {\n    buf [64]u8\n    n i64\n}\n"
        "fn (s *State) put(data []u8) void {\n    s.n = copy(s.buf[:], data)\n}\n"
        "fn (s *State) reset() void {\n    *s = State{n: 1}\n}\n"
        "fn filled(data []u8) i64 {\n"
        "    var s State\n    s.reset()\n    s.put(data)\n"
        "    snapshot := s\n    snapshot.put(data[:1])\n"
        "    return s.n + i64(snapshot.buf[0])\n"
        "}\n"
        "fn copied_out(dst []u8) i64 {\n    var b [16]u8\n    b[0] = 1\n    return copy(dst, b[:])\n}\n"
        "extern fn keep(f fn([]u8) i64) void\n"
        "fn main() void {\n    keep(filled)\n    keep(copied_out)\n}\n";
    const auto ir = compile_source_to_ir(source, "mem.baf", BuildProfile::Optimized, "mem");
    EXPECT_TRUE(ir.has_value());
    if (!ir) return;
    for (std::string_view name : {"baf_fn_p0_filled", "baf_fn_p0_copied_out"}) {
        const std::string_view fn = ir_function(*ir, name);
        EXPECT_TRUE(!fn.empty());
        EXPECT_TRUE(!fn.contains("baf_gc_alloc"));
    }
}

void test_runtime_mode_checks() {
    using namespace baf_lang;
    constexpr std::string_view prelude =
        "type Node struct {\n    value i64\n    next *Node\n}\n"
        "type Shape interface {\n    area() i64\n}\n"
        "fn (n Node) area() i64 { return n.value }\n"
        "fn (n *Node) poke() void { n.value++ }\n"
        "fn ordinary() void {}\n"
        "fn pair() (i64, bool) { return 1, true }\n"
        "extern fn baf_task_sem_acquire(sema *u32, lifo bool) void\n"
        "extern runtime fn baf_task_can_spin() bool\n"
        "runtime fn leaf(x i64) i64 { return x + 1 }\n"
        "runtime fn (n *Node) last() *Node {\n"
        "    for n.next != nil {\n        n = n.next\n    }\n    return n\n}\n"
        "var count i64 = 0\n"
        "var names []str\n"
        "const greeting str = \"hi\"\n";

    const auto check = [&](std::string_view source, std::string_view std_package_path) {
        DiagnosticEngine diag;
        const std::string text = std::string(prelude) + std::string(source);
        Lexer lexer(text, diag);
        const auto tokens = lexer.tokenize();
        Parser parser(tokens, diag);
        auto file = parser.parse_file();
        if (file && !diag.has_errors()) {
            TypeChecker checker(diag);
            (void)checker.check(*file, std_package_path);
        }
        return diag.format_all("runtime.baf");
    };

    const struct {
        std::string_view source;
        std::string_view error;
    } rejected[] = {
        {"runtime fn f() void { ordinary() }\n", "cannot call 'ordinary', which is not runtime-mode"},
        {"runtime fn f(n *Node) void { n.poke() }\n", "cannot call 'poke', which is not runtime-mode"},
        {"runtime fn f(s *u32) void { baf_task_sem_acquire(s, false) }\n", "cannot call 'baf_task_sem_acquire'"},
        {"runtime fn f(g fn() void) void { g() }\n", "cannot call a function value"},
        {"runtime fn f(s Shape) i64 { return s.area() }\n", "cannot call an interface method"},
        {"runtime fn f() *Node { return new(Node) }\n", "cannot use 'new'"},
        {"runtime fn f() []u8 { return make([]u8, 4) }\n", "cannot use 'make'"},
        {"runtime fn f() []u8 { return []u8{1} }\n", "cannot use a slice literal"},
        {"runtime fn f(s []u8) []u8 { return append(s, 1) }\n", "cannot use 'append'"},
        {"runtime fn f(s []u8) []u8 { return grow(s, 1) }\n", "cannot use 'grow'"},
        {"runtime fn f(a str, b str) str { return a + b }\n", "cannot concatenate strings"},
        {"runtime fn f(a str) str {\n    a += \"x\"\n    return a\n}\n", "cannot concatenate strings"},
        {"runtime fn f(b []u8) str { return str(b) }\n", "cannot convert a value to 'str'"},
        {"runtime fn f(s str) []u8 { return []u8(s) }\n", "cannot convert a value to a slice"},
        {"runtime fn f(x i64) any { return x }\n", "cannot convert 'i64' to 'any'"},
        {"runtime fn f(n Node) Shape { return n }\n", "cannot convert 'Node' to 'Shape'"},
        {"runtime fn f(x i64) *i64 { return &x }\n", "variable 'x' escape"},
        {"runtime fn f() *i64 {\n    x := 1\n    return &x\n}\n", "variable 'x' escape"},
        {"runtime fn f(x i64) fn() i64 { return () i64 => x }\n", "variable 'x' escape"},
        {"runtime fn f(x i64) fn() i64 { return () i64 => x }\n", "cannot capture variables"},
        {"runtime fn f(n Node) fn() i64 { return n.area }\n", "cannot use method 'area' as a value"},
        {"runtime fn f() void { defer leaf(1) }\n", "cannot use 'defer'"},
        {"runtime fn f(m map[i64]i64) i64 { return m[1] }\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) void { m[1] = 2 }\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) i64 { return len(m) }\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) bool {\n    _, ok := m[1]\n    return ok\n}\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) void { delete(m, 1) }\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) void { shrink(m) }\n", "cannot use maps"},
        {"runtime fn f(m map[i64]i64) void {\n    for _, v := range m {\n        _ = v\n    }\n}\n", "cannot use maps"},
        {"runtime fn f(s fn(fn(i64) bool) void) void {\n    for v := range s {\n        _ = v\n    }\n}\n", "cannot range over a function value"},
        {"runtime fn f(s fn(fn(i64) bool) error) error {\n    try for v := range s {\n        _ = v\n    }\n    return nil\n}\n", "cannot range over a function value"},
        {"runtime fn f(n *Node) void { n.next = nil }\n", "needs a write barrier"},
        {"runtime fn f(n *Node, m Node) void { *n = m }\n", "needs a write barrier"},
        {"runtime fn f(s []str) void { s[0] = \"x\" }\n", "needs a write barrier"},
        {"runtime fn f(s []*Node) void { s[0], s[1] = s[1], s[0] }\n", "needs a write barrier"},
        {"runtime fn f(a []str, b []str) i64 { return copy(a, b) }\n", "needs a write barrier"},
        {"runtime fn f() i64 { return len(names) }\n", "global 'names', which holds garbage-collected references"},
        {"runtime fn f(e error) void { panic(e) }\n", "cannot panic with an error value"},
        {"runtime fn f(x i64) void {\n    if x > 0 {\n        for {\n            ordinary()\n        }\n    }\n}\n",
         "cannot call 'ordinary'"},
        {"runtime fn f(x i64) void {\n    switch x {\n    case 1:\n        ordinary()\n    default:\n    }\n}\n",
         "cannot call 'ordinary'"},
        {"runtime fn f<T>(x T) []T { return make([]T, 1) }\nfn g() void { _ = f<i64>(1) }\n", "cannot use 'make'"},
        {"fn helper<T>(x T) T { return x }\nruntime fn f(x i64) i64 { return helper<i64>(x) }\n", "cannot call 'helper'"},
        {"runtime fn f() i64 {\n    var big [20000]u8\n    return i64(big[0])\n}\n", "cannot declare 'big' of 20000 bytes"},
        {"runtime fn f(a [20000]u8) u8 { return a[0] }\n", "cannot declare 'a' of 20000 bytes"},
        {"runtime intrinsic fn f() void\n", "expected"},
        {"intrinsic runtime fn f() void\n", "cannot be both 'intrinsic' and 'runtime'"},
    };
    for (const auto& c : rejected) {
        const std::string errors = check(c.source, "sync");
        if (!errors.contains(c.error)) {
            std::println(stderr, "runtime-mode check missed '{}' in:\n{}got: {}", c.error, c.source, errors);
            ++g_failures;
        }
    }

    constexpr std::string_view accepted[] = {
        "runtime fn f(n *Node) i64 { return leaf(n.last().value) }\n",
        "runtime fn f(n *Node, s []u8) void {\n    n.value = 3\n    s[0]++\n    count += len(s)\n}\n",
        "runtime fn f(a []u8, b str) i64 { return copy(a, b) }\n",
        "runtime fn f(n *Node) *i64 { return &n.value }\n",
        "runtime fn f(n *Node) Node {\n    local := *n\n    local.next = n\n    return local\n}\n",
        "runtime fn f(a str) bool { return a == greeting && baf_task_can_spin() }\n",
        "runtime fn f(s str) i64 {\n    n := 0\n    for _, c := range s {\n        n += i64(c)\n    }\n    return n\n}\n",
        "runtime fn f(k i64) i64 {\n    n := 0\n    for i := range k {\n        n += i\n    }\n    return n\n}\n",
        "runtime fn f(x i64) void {\n    if x < 0 {\n        panic(\"negative\")\n    }\n    panic(x)\n}\n",
        "runtime fn f(n *Node) Shape { return n }\n",
        "runtime fn f() (i64, error) { return 1, nil }\n",
        "runtime fn f(n *Node) i64 {\n    var a [4]i64\n    a[1] = n.value\n    a[2] += a[1]\n    return a[2] + len(a)\n}\n",
        "runtime fn f<T>(s []T, i i64) T { return s[i] }\nfn g(s []str) str { return f(s, 0) }\n",
        // 'runtime' is only special in front of 'fn'.
        "fn f(runtime i64) i64 { return runtime }\n",
    };
    for (std::string_view source : accepted) {
        const std::string errors = check(source, "sync");
        if (!errors.empty()) {
            std::println(stderr, "runtime-mode check rejected:\n{}got: {}", source, errors);
            ++g_failures;
        }
    }

    // Outside the standard library, the modifier is an error on every kind of function.
    for (std::string_view source : {"", "runtime fn f<T>(x T) T { return x }\n"}) {
        EXPECT_TRUE(check(source, "").contains("reserved for the standard library"));
    }
}

void test_runtime_mode_codegen() {
    using namespace baf_lang;
    // Declaring the task intrinsic and calling it makes this a program that uses tasks.
    constexpr std::string_view source =
        "type State struct {}\n"
        "type Node struct {\n    value i64\n    next *Node\n}\n"
        "intrinsic fn start_task(cancel u64, state *State, f fn() error, runner fn(*State, fn() error) void) void\n"
        "extern runtime fn baf_task_can_spin() bool\n"
        "fn run(s *State, f fn() error) void { _ = f() }\n"
        "fn spawn(s *State, f fn() error) void { start_task(0, s, f, run) }\n"
        "runtime fn find(n *Node, names []str, want str) i64 {\n"
        "    for n != nil {\n"
        "        for i := 0; i < len(names); i++ {\n"
        "            if names[i] == want && baf_task_can_spin() {\n"
        "                return n.value\n"
        "            }\n"
        "        }\n"
        "        for _, name := range names {\n"
        "            n.value += len(name)\n"
        "        }\n"
        "        n = n.next\n"
        "    }\n"
        "    return 0\n"
        "}\n"
        "fn caller(n *Node, names []str, want str) i64 { return find(n, names, want) }\n"
        "fn polls(names []str) i64 {\n"
        "    total := 0\n"
        "    for _, name := range names {\n        total += len(name)\n    }\n"
        "    return total\n"
        "}\n"
        // Passing the functions to outside code keeps the optimizer from dropping them.
        "extern fn keep_lookup(f fn(*Node, []str, str) i64) void\n"
        "extern fn keep_polls(f fn([]str) i64) void\n"
        "fn main() void {\n"
        "    spawn(nil, () error => nil)\n"
        "    keep_lookup(find)\n"
        "    keep_lookup(caller)\n"
        "    keep_polls(polls)\n"
        "}\n";
    // The optimizer inlines the poll, which leaves a load of the flag.
    const auto has_poll = [](std::string_view fn) {
        return fn.contains("baf_task_safepoint") || fn.contains("stop_requested");
    };
    for (BuildProfile profile : {BuildProfile::Debug, BuildProfile::Optimized}) {
        const auto ir = compile_source_to_ir(source, "task.baf", profile, "task");
        if (!ir) {
            std::println(stderr, "runtime-mode program failed to compile: {}", ir.error());
            ++g_failures;
            continue;
        }
        EXPECT_TRUE(has_poll(ir_function(*ir, "baf_fn_p0_polls")));
        for (std::string_view name : {"baf_fn_p0_find", "baf_fn_p0_caller"}) {
            const std::string_view fn = ir_function(*ir, name);
            EXPECT_TRUE(!fn.empty());
            EXPECT_TRUE(!has_poll(fn));
            EXPECT_TRUE(!fn.contains("gc.frame"));
            EXPECT_TRUE(!fn.contains("baf_gc_top_slot"));
            EXPECT_TRUE(!fn.contains("baf_gc_write_barrier"));
            EXPECT_TRUE(!fn.contains("baf_gc_alloc"));
        }
    }

    // A system call in runtime-mode code must not tell the scheduler that it may block.
    constexpr std::string_view calls =
        "intrinsic fn syscall1(num i64, a1 u64) i64\n"
        "runtime fn quiet() i64 { return syscall1(39, 0) }\n"
        "fn main() void { _ = quiet() }\n";
    const auto ir = compile_source_to_ir(calls, "sys.baf", BuildProfile::Debug, "sys");
    EXPECT_TRUE(ir.has_value());
    if (ir) {
        EXPECT_TRUE(!ir_function(*ir, "baf_fn_p0_quiet").empty());
        EXPECT_TRUE(!ir_function(*ir, "baf_fn_p0_quiet").contains("baf_task_block"));
    }
}

void test_exported_functions() {
    using namespace baf_lang;
    constexpr std::string_view source =
        "extern runtime fn baf_rt_memcmp(a *u8, b *u8, n i64) i32 { return i32(n) }\n"
        "extern fn baf_rt_join(a str, b str) str { return a + b }\n"
        "fn main() void { _ = \"a\" == \"b\" }\n";
    for (BuildProfile profile : {BuildProfile::Debug, BuildProfile::Optimized}) {
        const auto ir = compile_source_to_ir(source, "runtime.baf", profile, "runtime");
        EXPECT_TRUE(ir.has_value());
        if (!ir) continue;
        // Defined under their own names, even when no Baf code calls them.
        for (std::string_view name : {"baf_rt_memcmp", "baf_rt_join"}) {
            const std::string_view fn = ir_function(*ir, name);
            EXPECT_TRUE(!fn.empty());
            EXPECT_TRUE(!fn.starts_with("define internal"));
        }
    }

    const struct {
        std::string_view source;
        std::string_view std_package_path;
        std::string_view error;
    } rejected[] = {
        {"extern fn baf_f() void {}\nfn main() void {}\n", "", "are reserved for the standard library's 'runtime' package"},
        {"extern fn baf_f() void {}\nfn main() void {}\n", "sync", "are reserved for the standard library's 'runtime' package"},
        {"extern fn f() void {}\nfn main() void {}\n", "runtime", "must have a name that starts with 'baf_'"},
        {"extern runtime fn baf_f() *i64 { return new(i64) }\nfn main() void {}\n", "runtime", "cannot use 'new'"},
        {"extern fn baf_rt_memcmp(a i64) i32 { return 0 }\nfn main() void {}\n", "runtime",
         "does not match its other declarations"},
    };
    for (const auto& test : rejected) {
        const auto ir = compile_source_to_ir(test.source, "runtime.baf", BuildProfile::Debug, test.std_package_path);
        EXPECT_TRUE(!ir.has_value());
        if (!ir && !ir.error().contains(test.error)) {
            std::println(stderr, "expected '{}' in: {}", test.error, ir.error());
            ++g_failures;
        }
    }
}

void test_explicit_void_and_symmetry() {
    using namespace baf_lang;

    // 1. Valid return <void_expr>, defer + return <void_expr>, block/arrow symmetry, and <void> generics
    {
        DiagnosticEngine diag;
        std::string_view src =
            "fn step() void {}\n"
            "fn cleanup() void {}\n"
            "fn ret_void_call() void {\n"
            "    return step()\n"
            "}\n"
            "fn ret_void_with_defer() void {\n"
            "    defer cleanup()\n"
            "    return step()\n"
            "}\n"
            "fn ret_void_panic(cond bool) void {\n"
            "    if cond {\n"
            "        return panic(\"boom\")\n"
            "    }\n"
            "    return step()\n"
            "}\n"
            "fn wrap<T>(f fn() T) T {\n"
            "    return f()\n"
            "}\n"
            "fn comptime_wrap<T>(f fn() T) T {\n"
            "    comptime if is_same<T, void>() {\n"
            "        f()\n"
            "        return\n"
            "    } else {\n"
            "        return f()\n"
            "    }\n"
            "}\n"
            "type Runner<T> interface {\n"
            "    run() T\n"
            "}\n"
            "type VoidJob struct {}\n"
            "fn (v VoidJob) run() void { return step() }\n"
            "fn take_void_cb(cb fn() void) void { return cb() }\n"
            "fn main() void {\n"
            "    ret_void_call()\n"
            "    ret_void_with_defer()\n"
            "    ret_void_panic(false)\n"
            "    a := () => step()\n"
            "    b := () => { return step() }\n"
            "    c := () void => step()\n"
            "    d := () void => { return step() }\n"
            "    a(); b(); c(); d()\n"
            "    take_void_cb(() => step())\n"
            "    take_void_cb(() => { return step() })\n"
            "    wrap(step)\n"
            "    wrap<void>(step)\n"
            "    wrap(() => step())\n"
            "    wrap(() => { return step() })\n"
            "    comptime_wrap<void>(step)\n"
            "    _ = comptime_wrap<i64>(() => 42)\n"
            "    var r Runner<void> = VoidJob{}\n"
            "    r.run()\n"
            "}\n";
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        EXPECT_TRUE(!diag.has_errors());
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        EXPECT_TRUE(!diag.has_errors());
        if (file) {
            TypeChecker tc(diag);
            auto sema = tc.check(*file);
            EXPECT_TRUE(sema.has_value());
            EXPECT_TRUE(!diag.has_errors());
            if (sema) {
                LLVMCodegen cg(diag, BuildProfile::Debug);
                auto ir = cg.emit_ir(*file, *sema, "void_symmetry_test");
                EXPECT_TRUE(ir.has_value());
                EXPECT_TRUE(!diag.has_errors());
            }
        }
    }

    // 2. Sema rejections: returning non-void from void, returning void from non-void,
    //    and <void> used in invalid value/field/param/constraint positions
    const char* bad_cases[] = {
        "fn f() void { return 1 }\nfn main() void {}\n",
        "fn step() void {}\nfn f() i64 { return step() }\nfn main() void {}\n",
        "fn main() void { f := () void => 1; _ = f }\n",
        "fn main() void { f := () void => { return 1 }; _ = f }\n",
        "fn step() void {}\nfn main() void { f := (b bool) => { if b { return step() }; return 1 }; _ = f }\n",
        "fn take(cb fn() void) void { cb() }\nfn main() void { take(() => 1) }\n",
        "fn take(cb fn() void) void { cb() }\nfn main() void { take(() => { return 1 }) }\n",
        "type Box<T> struct { v T }\nfn main() void { var b Box<void>; _ = b }\n",
        "fn id<T>(x T) T { return x }\nfn main() void { _ = id<void> }\n",
        "type Set<K comparable> struct { dummy i64 }\nfn main() void { var s Set<void>; _ = s }\n",
        "type I interface { m() void }\nfn g<T I>() void {}\nfn main() void { g<void>() }\n",
        "type Sink<T> interface { put(x T) void }\nfn main() void { var s Sink<void>; _ = s }\n",
    };
    for (const char* src : bad_cases) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (!file) continue;
        TypeChecker tc(diag);
        auto sema = tc.check(*file);
        EXPECT_TRUE(!sema.has_value());
        EXPECT_TRUE(diag.has_errors());
    }
}

void test_runtime_safety_checks() {
    using namespace baf_lang;
    DiagnosticEngine diag;
    const char* src =
        "type Pair struct { x i64 }\n"
        "fn (p Pair) get_x() i64 { return p.x }\n"
        "fn deref_read(p *Pair) i64 {\n"
        "    a := (*p).x\n"
        "    b := p.x\n"
        "    c := p.get_x()\n"
        "    return a + b + c\n"
        "}\n"
        "fn deref_write(p *i64, q *Pair) void {\n"
        "    *p = 7\n"
        "    q.x = *p\n"
        "}\n"
        "fn div_mod(a i64, b i64, c u64, d u64) i64 {\n"
        "    a /= b\n"
        "    a %= b\n"
        "    return (a / b) + (a % b) + i64(c / d) + i64(c % d)\n"
        "}\n"
        "fn shifts(a i64, b i64, c u64, d u64) i64 {\n"
        "    return (a << b) + (a >> b) + i64(c << d) + i64(c >> d)\n"
        "}\n"
        "fn main() void {\n"
        "    var p Pair\n"
        "    var n i64 = 1\n"
        "    deref_write(&n, &p)\n"
        "    _ = deref_read(&p)\n"
        "    _ = div_mod(10, 2, u64(10), u64(2))\n"
        "    _ = shifts(10, 2, u64(10), u64(2))\n"
        "}\n";
    Lexer lex(src, diag);
    auto toks = lex.tokenize();
    EXPECT_TRUE(!diag.has_errors());
    Parser parser(toks, diag);
    auto file = parser.parse_file();
    EXPECT_TRUE(file.has_value());
    if (!file) return;
    TypeChecker tc(diag);
    auto sema = tc.check(*file);
    EXPECT_TRUE(sema.has_value());
    EXPECT_TRUE(!diag.has_errors());
    if (!sema) return;
    LLVMCodegen cg(diag, BuildProfile::Debug);
    auto ir = cg.emit_ir(*file, *sema, "safety_checks_test");
    EXPECT_TRUE(ir.has_value());
    EXPECT_TRUE(!diag.has_errors());
    if (!ir) return;
    EXPECT_TRUE(ir->find("baf_rt_nil_ptr_panic") != std::string::npos);
    EXPECT_TRUE(ir->find("baf_rt_div_zero_panic") != std::string::npos);
    EXPECT_TRUE(ir->find("baf_rt_neg_shift_panic") != std::string::npos);
    EXPECT_TRUE(ir->find("shift.in_range") != std::string::npos);
    EXPECT_TRUE(ir->find("div.overflow") != std::string::npos);
}

} // namespace

void test_array_types() {
    using namespace baf_lang;
    const auto check = [](std::string_view source) {
        DiagnosticEngine diag;
        const std::string text(source);
        Lexer lexer(text, diag);
        const auto tokens = lexer.tokenize();
        Parser parser(tokens, diag);
        auto file = parser.parse_file();
        if (file && !diag.has_errors()) {
            TypeChecker checker(diag);
            (void)checker.check(*file, "");
        }
        return diag.format_all("arrays.baf");
    };

    const struct {
        std::string_view source;
        std::string_view error;
    } rejected[] = {
        {"fn f() void {\n    var a [3]i64\n    _ = a[3]\n}\n", "index 3 is out of range for '[3]i64'"},
        {"fn f() void {\n    var a [3]i64\n    _ = a[-1]\n}\n", "out of range"},
        {"fn f() void {\n    var a [3]i64\n    _ = a[1:4]\n}\n", "out of range"},
        {"fn f() void { _ = [2]i64{1, 2, 3} }\n", "3 elements"},
        {"fn f(n i64) void {\n    var a [n]i64\n    _ = a\n}\n", "constant"},
        {"fn f() void {\n    var a [-1]i64\n    _ = a\n}\n", "negative"},
        {"fn f() void {\n    var a [2.5]i64\n    _ = a\n}\n", "integer"},
        {"fn f() void { _ = [...]i64{1, 2} }\n", "'...' is not supported yet"},
        {"type T struct {\n    grid [64][65]str\n}\n", "'[64][65]str' holds more than 4096 garbage-collected references"},
        {"type T struct {\n    big [5000]E\n}\ntype E struct {\n    p *T\n}\n", "holds more than 4096"},
        {"fn f(a [2][]i64, b [2][]i64) bool { return a == b }\n", "array '[2][]i64' has non-comparable element type '[]i64'"},
        {"fn f(a [2]i64, b [3]i64) void { a = b }\n", "cannot assign '[3]i64' to '[2]i64'"},
        {"fn f() []i64 { return g()[:] }\nfn g() [2]i64 { return [2]i64{} }\n", "not addressable"},
        {"type T struct {\n    inner [2]T\n}\n", "recursive"},
        {"extern fn c_fill(a [4]u8) void\n", "cannot take or return an array"},
    };
    for (const auto& c : rejected) {
        const std::string errors = check(c.source);
        if (!errors.contains(c.error)) {
            std::println(stderr, "array check missed '{}' in:\n{}got: {}", c.error, c.source, errors);
            ++g_failures;
        }
    }

    constexpr std::string_view accepted[] = {
        "const N = 4\ntype Grid struct {\n    cells [N][N * 2]u8\n}\n"
        "fn f(g *Grid) i64 {\n    g.cells[3][7] = 1\n    return len(g.cells[0])\n}\n",
        "var table = [3]i64{1, 2}\nfn f() i64 {\n    t := table\n    t[2] = 5\n    return t[2] + table[0]\n}\n",
        "fn f() []i64 {\n    var a [4]i64\n    for i, v := range a {\n        a[i] = v + i64(i)\n    }\n    return a[1:3]\n}\n",
        "fn f(a [2]i64, b [2]i64) bool { return a == b }\n",
        "fn f(a [4]f64) [4]f64 {\n    p := &a[2]\n    *p = 1.5\n    return a\n}\n",
        "fn first<T>(a [2]T) T { return a[0] }\nfn f() u8 { return first([2]u8{7, 8}) }\n",
        "fn f(i i64) i64 {\n    var a [3]i64\n    return a[i]\n}\n",
        "type Node struct {\n    next [16]*Node\n    names [4]str\n}\n"
        "fn f(n *Node) str {\n    var local [2]Node\n    local[1] = *n\n    return local[1].names[3]\n}\n",
        "type Trie struct {\n    kids [256]*Trie\n}\nfn f() [4096]*Trie {\n    var a [4096]*Trie\n    return a\n}\n",
        "fn f(xs [3]any, fs [2]fn() i64) i64 {\n    m := map[str][2][]u8{}\n    _ = m\n    return fs[1]() + len(xs)\n}\n",
    };
    for (std::string_view source : accepted) {
        const std::string errors = check(source);
        if (!errors.empty()) {
            std::println(stderr, "array check rejected:\n{}got: {}", source, errors);
            ++g_failures;
        }
    }
}

// A redeclared type name must not crash the checker: the first declaration wins and
// only the redeclaration is reported. Used to segfault calling methods of a generic
// struct when a later plain struct reused its name.
void test_redeclared_types() {
    using namespace baf_lang;
    auto check_errors = [](std::string_view src) {
        DiagnosticEngine diag;
        Lexer lex(src, diag);
        auto toks = lex.tokenize();
        Parser parser(toks, diag);
        auto file = parser.parse_file();
        EXPECT_TRUE(file.has_value());
        if (!file) return std::vector<std::string>{};
        TypeChecker tc(diag);
        (void)tc.check(*file);
        std::vector<std::string> msgs;
        for (const auto& d : diag.diagnostics()) msgs.push_back(d.message);
        return msgs;
    };

    {
        auto msgs = check_errors(
            "type Box<T> struct {\n"
            "    val T\n"
            "}\n"
            "fn (b *Box<T>) get() T {\n"
            "    return b.val\n"
            "}\n"
            "fn (b *Box<T>) transform<U>(f fn(T) U) Box<U> {\n"
            "    return Box<U>{val: f(b.val)}\n"
            "}\n"
            "type Box struct {\n"
            "    n i64\n"
            "}\n"
            "fn main() void {\n"
            "    text := Box<str>{val: \"four\"}\n"
            "    a := text.transform<i64>(v => len(v))\n"
            "    b := text.transform((v str) => len(v))\n"
            "    c := text.get()\n"
            "    _ = a\n"
            "    _ = b\n"
            "    _ = c\n"
            "}\n");
        EXPECT_EQ(msgs.size(), size_t{1});
        EXPECT_TRUE(!msgs.empty() && msgs[0] == "redeclaration of top-level symbol 'Box'");
    }

    // The dropped declaration's fields are not merged into the surviving struct.
    {
        auto msgs = check_errors(
            "type P struct {\n"
            "    x i64\n"
            "}\n"
            "type P struct {\n"
            "    y i64\n"
            "}\n"
            "fn main() void {\n"
            "    p := P{x: 1}\n"
            "    _ = p.y\n"
            "}\n");
        EXPECT_EQ(msgs.size(), size_t{2});
        EXPECT_TRUE(msgs.size() == 2 && msgs[0] == "redeclaration of top-level symbol 'P'");
        EXPECT_TRUE(msgs.size() == 2 && msgs[1].find("'y'") != std::string::npos);
    }
}

void test_inferred_struct_literals() {
    using namespace baf_lang;
    const auto check = [](std::string_view source) {
        DiagnosticEngine diag;
        const std::string text(source);
        Lexer lexer(text, diag);
        const auto tokens = lexer.tokenize();
        Parser parser(tokens, diag);
        auto file = parser.parse_file();
        if (file && !diag.has_errors()) {
            TypeChecker checker(diag);
            (void)checker.check(*file, "");
        }
        return diag.format_all("lit.baf");
    };
    constexpr std::string_view prelude =
        "type P struct {\n    x i64\n    y i64\n}\n"
        "type L struct {\n    a P\n    b P\n}\n"
        "type I interface { f() void }\n"
        "fn take(p P) i64 { return p.x }\n"
        "fn take_i(i I) void {}\n"
        "fn take_any(a any) void {}\n"
        "fn id<T>(v T) T { return v }\n"
        "fn first<T>(xs []T) T { return xs[0] }\n"
        "fn first_or<T>(xs []T, v T) T { return v }\n"
        "fn sum(xs []i64) i64 { return len(xs) }\n"
        "fn rest(xs ...i64) void {}\n";

    const struct {
        std::string_view body;
        std::string_view error;
    } rejected[] = {
        {"x := {1, 2}\n_ = x", "cannot infer type of slice literal; write `[]T{...}`"},
        {"x := {x: 1}\n_ = x", "cannot infer type of struct literal; write `Name{...}`"},
        {"x := {}\n_ = x", "cannot infer type of literal; write `Name{}` or `[]T{}`"},
        {"var a any = {1, 2}\n_ = a", "expected type 'any' is not a struct"},
        {"take_any({})", "expected type 'any' is not a struct"},
        {"take_i({})", "expected type 'I' is not a struct"},
        {"var n i64 = {1}\n_ = n", "expected type 'i64' is not a struct"},
        {"var p *P = {1, 2}\n_ = p", "is a pointer; write `&P{...}`"},
        {"var p *P = &{1, 2}\n_ = p", "behind '&'; write `&P{...}`"},
        {"_ = id({1, 2})", "cannot infer type argument 'T'"},
        {"_ = take({z: 1})", "unknown field 'z' in struct 'P'"},
        {"_ = take({x: 1, y: \"a\"})", "cannot use 'str' as field 'y' of type 'i64'"},
        {"_ = take({x: 1, 2})", "cannot mix named and positional fields"},
        {"_ = []P{{x: 1}, {x: {3}}}", "expected type 'i64' is not a struct"},
        {"_ = [][]P{{x: 1}}", "literal of slice type '[]P' cannot name fields"},
        {"take_any({1, 2})", "expected type 'any' is not a struct or slice"},
        {"take_i({1, 2})", "expected type 'I' is not a struct or slice"},
        {"var p *[]i64 = {1, 2}\n_ = p", "expected type '*[]i64' is not a struct or slice"},
        {"var p *[]i64 = &{1, 2}\n_ = p", "behind '&'"},
        {"var s []i64 = {1, \"a\"}\n_ = s", "cannot use 'str' as element of type 'i64'"},
        {"var a [2]i64 = {1, 2}\n_ = a", "cannot infer type of array literal; write `[2]i64{...}`"},
        {"var a [2]i64 = {}\n_ = a", "cannot infer type of array literal; write `[2]i64{...}`"},
        {"_ = [][2]i64{{1, 2}}", "cannot infer type of array literal; write `[2]i64{...}`"},
        {"var m map[str]i64 = {}\n_ = m", "cannot infer type of map literal; write `map[str]i64{...}`"},
        {"rest({1, 2})", "expected type 'i64' is not a struct or slice"},
        {"_ = first({1, 2})", "cannot infer type argument 'T'"},
        {"_ = len({1, 2})", "cannot infer type of slice literal"},
        {"p := P{}\nif p.x == {x: 1} {\n}", "expected expression, got '{'"},
        // Fields are always named, so reordering a struct's fields cannot change a literal.
        {"_ = take({1, 2})", "struct literal of 'P' must name its fields: write `{x: ..., y: ...}`"},
        {"_ = take({1})", "struct literal of 'P' must name its fields: write `{x: ...}`"},
        {"_ = P{1, 2}", "struct literal of 'P' must name its fields: write `P{x: ..., y: ...}`"},
        {"_ = []P{{1, 2}}", "must name its fields"},
        {"_ = L{a: {1, 2}}", "must name its fields"},
    };
    for (const auto& c : rejected) {
        const std::string source = std::format("{}fn f() void {{\n{}\n}}\n", prelude, c.body);
        const std::string errors = check(source);
        if (!errors.contains(c.error)) {
            std::println(stderr, "inferred struct literal check missed '{}' in:\n{}got: {}", c.error, source, errors);
            ++g_failures;
        }
    }
    // Package-level initializers need a declared type too.
    // A slice literal is no more a compile-time value there than `[]T{...}` is.
    const struct {
        std::string_view source;
        std::string_view error;
    } rejected_globals[] = {
        {"var g = {1}\n", "cannot infer type of slice literal"},
        {"const C = {x: 1}\n", "cannot infer type of struct literal"},
        {"var g []i64 = {1}\n", "must be a compile-time value or nil"},
        {"type S struct { v []i64 }\nvar g = S{v: {1}}\n", "must be a compile-time value or nil"},
    };
    for (const auto& [source, error] : rejected_globals) {
        const std::string errors = check(source);
        if (!errors.contains(error)) {
            std::println(stderr, "inferred struct literal check missed package-level case:\n{}got: {}", source, errors);
            ++g_failures;
        }
    }

    constexpr std::string_view accepted[] = {
        "_ = []P{{x: 1, y: 2}, {x: 3}, {}}\n_ = [2]P{{y: 2}}\n_ = []i64{1, 2}\n_ = [2]u8{1, 2}",
        "_ = map[str]P{\"a\": {x: 1, y: 2}, \"b\": {y: 3}}",
        "_ = L{a: {x: 1, y: 2}, b: {x: 3}}\n_ = L{b: {}}",
        "_ = take({x: 1, y: 2}) + take({})",
        "var p P = {x: 1, y: 2}\np = {x: 3}\nps := []P{{}}\nps[0] = {y: 4}\nps = append(ps, {x: 5})\n_ = p",
        "g := (n i64) P => {\n    return {x: n, y: n}\n}\n_ = g",
        "_ = id(P{x: 1})\n_ = id<P>({y: 2})",
        "x := 1\nif x > 0 {\n    _ = take({x: x, y: x})\n}\nfor i := 0; i < 2; i++ {\n}\nswitch x {\ncase 1:\n}",
        "{\n    _ = take({})\n}",
        "_ = sum({1, 2}) + sum({})\nrest(...{1, 2})",
        "_ = [][]P{{{x: 1}, {}}, {}}\n_ = [2][]i64{{1}, {2, 3}}\n_ = map[str][]i64{\"a\": {1, 2}}",
        "var s []i64 = {1, 2}\ns = {}\nss := [][]i64{s}\nss[0] = {3}\nss = append(ss, {4, 5})",
        "_ = first<i64>({1, 2}) + first_or({1, 2}, 3)",
        "g := (n i64) []i64 => {\n    return {n, n}\n}\n_ = g",
    };
    for (std::string_view body : accepted) {
        const std::string source = std::format("{}fn f() void {{\n{}\n}}\n", prelude, body);
        const std::string errors = check(source);
        if (!errors.empty()) {
            std::println(stderr, "inferred struct literal check rejected:\n{}got: {}", source, errors);
            ++g_failures;
        }
    }
    for (std::string_view source : {
             "type P struct { x i64\n y i64 }\nfn f() (P, P) { return {x: 1, y: 2}, {} }\n",
             "type P struct { x i64 }\nfn f() P { return {x: 1} }\n",
             "fn f() ([]i64, []str) { return {1}, {} }\n",
             "type S struct { v []i64 }\nfn f() S { return {v: {3}} }\n",
             "type Names = []str\nfn f() Names { return {\"a\"} }\n",
             "fn g<T>(a T, b T) []T { return {a, b} }\nfn f() i64 { return len(g(1, 2)) + len(g(\"a\", \"b\")) }\n",
             "type P struct { x i64 }\nconst C P = {x: 1}\nvar g = [2]P{{}, {x: 2}}\n",
             "type Box<T> struct { v T }\ntype P struct { x i64 }\nfn f() Box<P> { return {v: {x: 1}} }\n",
         }) {
        const std::string errors = check(source);
        if (!errors.empty()) {
            std::println(stderr, "inferred struct literal check rejected:\n{}got: {}", source, errors);
            ++g_failures;
        }
    }
}

void test_baf_version_check() {
    using namespace baf_lang;
    EXPECT_TRUE(check_baf_version("0.2.5", "0.2.5").has_value());
    EXPECT_TRUE(check_baf_version("0.2.4", "0.2.5").has_value());
    EXPECT_TRUE(check_baf_version("0.2.5", "0.2.5-1-g606d625-dirty").has_value());
    EXPECT_TRUE(check_baf_version("0.2.0", "0.10.0").has_value());
    EXPECT_TRUE(check_baf_version("0.9.9", "1.0.0").has_value());
    EXPECT_TRUE(check_baf_version("0.0.0", "0.2.5").has_value());

    const auto newer_patch = check_baf_version("0.2.6", "0.2.5-1-g606d625-dirty");
    EXPECT_TRUE(!newer_patch.has_value());
    EXPECT_TRUE(newer_patch.error().find("requires baf 0.2.6 or newer (this is baf 0.2.5-1-g606d625-dirty)") !=
                std::string::npos);
    EXPECT_TRUE(!check_baf_version("0.3.0", "0.2.5").has_value());
    EXPECT_TRUE(!check_baf_version("1.0.0", "0.9.9").has_value());
    EXPECT_TRUE(!check_baf_version("0.10.0", "0.2.0").has_value());

    // 0.0.0 and unparseable compiler versions skip the minimum-version gate.
    EXPECT_TRUE(check_baf_version("9.9.9", "0.0.0").has_value());
    EXPECT_TRUE(check_baf_version("9.9.9", "0.0.0-dev").has_value());
    EXPECT_TRUE(check_baf_version("9.9.9", "0.0.0-dev-abc1234-dirty").has_value());
    EXPECT_TRUE(check_baf_version("9.9.9", "dev").has_value());

    // Manifest syntax is still validated even when the compiler version is 0.0.0.
    for (const std::string_view bad : {
             "", "v0.2.5", "0.2", "0.2.5.0", "01.2.3", "0.02.5", "0.2.05",
             "0.2.5-dev", "0.2.5 ", " 0.2.5", "99999999999999999999.0.0",
         }) {
        const auto res = check_baf_version(bad, "0.0.0-dev");
        EXPECT_TRUE(!res.has_value());
        EXPECT_TRUE(res.error().find("must be a version such as \"0.2.5\"") != std::string::npos);
    }
}

int main() {
    test_lexer_asi_and_keywords();
    test_baf_version_check();
    test_formatter();
    test_parser_disambiguation_and_methods();
    test_interface_decls();
    test_builtin_type_set();
    test_intrinsic_and_variadic_any();
    test_user_variadic_functions();
    test_typechecker_valid_and_errors();
    test_enums();
    test_payload_enums();
    test_new_language_features();
    test_arrow_closures();
    test_runtime_gc_direct();
    test_runtime_slice_gc();
    test_runtime_memmove();
    test_runtime_gc_large_allocations();
    test_ir_emission();
    test_builtin_error_and_panic();
    test_try_and_or();
    test_demand_driven_codegen();
    test_gc_frame_sinking();
    test_array_slice_promotion();
    test_mem_intrinsic_promotion();
    test_runtime_mode_checks();
    test_runtime_mode_codegen();
    test_exported_functions();
    test_explicit_void_and_symmetry();
    test_runtime_safety_checks();
    test_array_types();
    test_redeclared_types();
    test_inferred_struct_literals();

    if (g_failures == 0) {
        std::println("All compiler unit tests passed.");
        return 0;
    }
    std::println(stderr, "{} test(s) failed.", g_failures);
    return 1;
}
