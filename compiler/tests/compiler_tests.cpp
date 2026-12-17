#include "diag/diagnostic.hpp"
#include "baf_runtime.h"
#include "driver/driver.hpp"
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
    const BafTypeDesc node_desc{"Node", sizeof(Node), 1, ptr_offsets, nullptr, nullptr, nullptr};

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

void test_runtime_slice_and_map_gc() {
    baf_rt_init();

    struct Box {
        int64_t v;
    };
    const BafTypeDesc box_desc{"Box", sizeof(Box), 0, nullptr, nullptr, nullptr, nullptr};
    const BafTypeDesc ptr_desc{"*Box", sizeof(void*), 1, (const uint64_t[]){0}, nullptr, nullptr, nullptr};
    const BafTypeDesc str_desc{"string", sizeof(BafString), 0, nullptr, nullptr, nullptr, nullptr};

    struct Frame1 {
        BafGcFrame* prev;
        uint64_t root_count;
        void* roots[2];
    };
    Frame1 frame{nullptr, 2, {nullptr, nullptr}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    // Test slice interior pointer keeping backing array and elements alive
    BafSlice s = baf_slice_make(&ptr_desc, 0, 0);
    for (int i = 0; i < 6; ++i) {
        auto* b = static_cast<Box*>(baf_gc_alloc(&box_desc));
        b->v = i * 10;
        frame.roots[0] = s.data;
        frame.roots[1] = b;
        s = baf_slice_append(s, &ptr_desc, &b);
    }
    // Create sub-slice starting at index 2 (interior pointer!)
    void* sub_ptr = static_cast<uint8_t*>(s.data) + 2 * sizeof(void*);
    frame.roots[0] = sub_ptr;
    frame.roots[1] = nullptr;
    baf_gc_collect();
    // 1 backing array + 6 Box elements = 7 live objects!
    EXPECT_EQ(baf_gc_live_objects(), int64_t{7});

    // Clear slice root and test map GC tracing
    frame.roots[0] = nullptr;
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{0});

    BafMap* m = baf_map_make(&str_desc, &ptr_desc, true, 4);
    frame.roots[0] = m;
    auto* b1 = static_cast<Box*>(baf_gc_alloc(&box_desc));
    b1->v = 42;
    frame.roots[1] = b1;
    BafString k1{"answer", 6};
    baf_map_set(m, &k1, &b1);
    frame.roots[1] = nullptr;

    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{2}); // BafMap + b1
    Box* out = nullptr;
    EXPECT_TRUE(baf_map_get(m, &k1, &out, sizeof(out)));
    EXPECT_EQ(out->v, int64_t{42});

    // Grow the table out of inline storage while the original value is live.
    uint64_t allocs_before = 0;
    uint64_t bytes_before = 0;
    baf_gc_allocation_totals(&allocs_before, &bytes_before);
    for (BafString key : {BafString{"b", 1}, BafString{"c", 1}, BafString{"d", 1},
                          BafString{"e", 1}, BafString{"f", 1}}) {
        Box* empty = nullptr;
        baf_map_set(m, &key, &empty);
    }
    EXPECT_EQ(baf_map_len(m), int64_t{6});
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{2});
    uint64_t allocs_after = 0;
    uint64_t bytes_after = 0;
    baf_gc_allocation_totals(&allocs_after, &bytes_after);
    EXPECT_EQ(allocs_after - allocs_before, uint64_t{1});
    EXPECT_EQ(bytes_after - bytes_before, 16 * (1 + sizeof(BafString) + sizeof(void*)));
    EXPECT_TRUE(baf_map_get(m, &k1, &out, sizeof(out)));
    EXPECT_EQ(out->v, int64_t{42});
    EXPECT_TRUE(!baf_map_get(nullptr, &k1, &out, sizeof(out)));
    EXPECT_TRUE(out == nullptr);

    baf_map_delete(m, &k1);
    baf_gc_collect();
    EXPECT_EQ(baf_gc_live_objects(), int64_t{1}); // Only BafMap remains

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    baf_rt_shutdown();
}

void test_runtime_map_hashing() {
    baf_rt_init();

    const BafTypeDesc str_desc{"str", sizeof(BafString), 0, nullptr, nullptr, nullptr, nullptr};
    const BafTypeDesc i64_desc{"i64", sizeof(int64_t), 0, nullptr, nullptr, nullptr, nullptr};
    const BafTypeDesc i32_desc{"i32", sizeof(int32_t), 0, nullptr, nullptr, nullptr, nullptr};
    const BafTypeDesc u16_desc{"u16", sizeof(uint16_t), 0, nullptr, nullptr, nullptr, nullptr};
    const BafTypeDesc u8_desc{"u8", sizeof(uint8_t), 0, nullptr, nullptr, nullptr, nullptr};

    struct Frame4 {
        BafGcFrame* prev;
        uint64_t root_count;
        void* roots[4];
    };
    Frame4 frame{nullptr, 4, {nullptr, nullptr, nullptr, nullptr}};
    baf_gc_push_frame(reinterpret_cast<BafGcFrame*>(&frame));

    // Exercise all hash_bytes length boundaries (0, 1..3, 4..16, 17..48, >48).
    BafMap* sm = baf_map_make(&str_desc, &i64_desc, true, 0);
    frame.roots[0] = sm;
    std::vector<std::string> storage;
    const std::vector<size_t> lengths{0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 32, 48, 49, 100};
    for (size_t idx = 0; idx < lengths.size(); ++idx) {
        std::string s(lengths[idx], static_cast<char>('a' + (idx % 26)));
        if (!s.empty()) {
            s.back() = static_cast<char>('A' + (idx % 26));
        }
        storage.push_back(std::move(s));
    }
    for (size_t idx = 0; idx < storage.size(); ++idx) {
        BafString key{storage[idx].empty() ? nullptr : storage[idx].data(),
                      static_cast<int64_t>(storage[idx].size())};
        int64_t val = static_cast<int64_t>(idx + 100);
        baf_map_set(sm, &key, &val);
    }
    EXPECT_EQ(baf_map_len(sm), static_cast<int64_t>(storage.size()));
    for (size_t idx = 0; idx < storage.size(); ++idx) {
        BafString key{storage[idx].data(), static_cast<int64_t>(storage[idx].size())};
        int64_t out = 0;
        EXPECT_TRUE(baf_map_get(sm, &key, &out, sizeof(out)));
        EXPECT_EQ(out, static_cast<int64_t>(idx + 100));
    }
    BafString missing_empty{"", 0};
    int64_t out = -1;
    EXPECT_TRUE(baf_map_get(sm, &missing_empty, &out, sizeof(out)));
    EXPECT_EQ(out, int64_t{100});
    BafString not_present{"missing-key", 11};
    EXPECT_TRUE(!baf_map_get(sm, &not_present, &out, sizeof(out)));

    // Exercise 1, 2, 4-byte key widths.
    BafMap* m8 = baf_map_make(&u8_desc, &i64_desc, false, 0);
    BafMap* m16 = baf_map_make(&u16_desc, &i64_desc, false, 0);
    BafMap* m32 = baf_map_make(&i32_desc, &i64_desc, false, 0);
    frame.roots[1] = m8;
    frame.roots[2] = m16;
    frame.roots[3] = m32;
    for (int i = 0; i < 20; ++i) {
        uint8_t k8 = static_cast<uint8_t>(i);
        uint16_t k16 = static_cast<uint16_t>(i * 300);
        int32_t k32 = i * 100000;
        int64_t v = i * 7;
        baf_map_set(m8, &k8, &v);
        baf_map_set(m16, &k16, &v);
        baf_map_set(m32, &k32, &v);
    }
    for (int i = 0; i < 20; ++i) {
        uint8_t k8 = static_cast<uint8_t>(i);
        uint16_t k16 = static_cast<uint16_t>(i * 300);
        int32_t k32 = i * 100000;
        int64_t v = -1;
        EXPECT_TRUE(baf_map_get(m8, &k8, &v, sizeof(v)) && v == i * 7);
        EXPECT_TRUE(baf_map_get(m16, &k16, &v, sizeof(v)) && v == i * 7);
        EXPECT_TRUE(baf_map_get(m32, &k32, &v, sizeof(v)) && v == i * 7);
    }

    // Verify per-map randomized seeds produce distinct table layouts for identical inputs.
    BafMap* ia = baf_map_make(&i64_desc, &i64_desc, false, 32);
    BafMap* ib = baf_map_make(&i64_desc, &i64_desc, false, 32);
    frame.roots[0] = ia;
    frame.roots[1] = ib;
    for (int64_t k = 0; k < 32; ++k) {
        baf_map_set(ia, &k, &k);
        baf_map_set(ib, &k, &k);
    }
    std::vector<int64_t> order_ia;
    std::vector<int64_t> order_ib;
    BafMapIter it_ia = baf_map_iter_init(ia);
    BafMapIter it_ib = baf_map_iter_init(ib);
    int64_t key_tmp = 0;
    while (baf_map_iter_next(&it_ia, &key_tmp, nullptr)) {
        order_ia.push_back(key_tmp);
    }
    while (baf_map_iter_next(&it_ib, &key_tmp, nullptr)) {
        order_ib.push_back(key_tmp);
    }
    EXPECT_EQ(order_ia.size(), size_t{32});
    EXPECT_EQ(order_ib.size(), size_t{32});
    EXPECT_TRUE(order_ia != order_ib);

    BafMap* sa = baf_map_make(&str_desc, &i64_desc, true, 32);
    BafMap* sb = baf_map_make(&str_desc, &i64_desc, true, 32);
    frame.roots[2] = sa;
    frame.roots[3] = sb;
    std::vector<std::string> skeys;
    for (int i = 0; i < 32; ++i) {
        skeys.push_back(std::format("key-{:02d}", i));
    }
    for (int i = 0; i < 32; ++i) {
        BafString ks{skeys[i].data(), static_cast<int64_t>(skeys[i].size())};
        int64_t v = i;
        baf_map_set(sa, &ks, &v);
        baf_map_set(sb, &ks, &v);
    }
    std::vector<int64_t> order_sa;
    std::vector<int64_t> order_sb;
    BafMapIter it_sa = baf_map_iter_init(sa);
    BafMapIter it_sb = baf_map_iter_init(sb);
    int64_t val_tmp = 0;
    while (baf_map_iter_next(&it_sa, nullptr, &val_tmp)) {
        order_sa.push_back(val_tmp);
    }
    while (baf_map_iter_next(&it_sb, nullptr, &val_tmp)) {
        order_sb.push_back(val_tmp);
    }
    EXPECT_EQ(order_sa.size(), size_t{32});
    EXPECT_EQ(order_sb.size(), size_t{32});
    EXPECT_TRUE(order_sa != order_sb);

    baf_gc_pop_frame(reinterpret_cast<BafGcFrame*>(&frame));
    baf_rt_shutdown();
}

void test_runtime_gc_large_allocations() {
    baf_rt_init();

    const BafTypeDesc byte_desc{"u8", 1, 0, nullptr, nullptr, nullptr, nullptr};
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
        {"fn foo(args ...i64) void {}\n"},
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
            "fn op<K, V>(m map[K]V, key K, f fn(V) void) void {\n"
            "    v := m[key]\n"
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
            "    m := map[str]u64{\"foo\": 3}\n"
            "    op(m, \"foo\", v => consume(v))\n"
            "    op(m, \"foo\", (v) => consume(v))\n"
            "    op(m, \"foo\", (v u64) => { consume(v) })\n"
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
            "    m1 := map[str]i64{\"a\": 10}\n"
            "    m2 := map[str]i64{\"b\": 20}\n"
            "    flags := map[str]bool{\"on\": true}\n"
            "    fallback := false\n"
            "    if flags[\"on\"] or fallback {\n"
            "        _ = m1[\"missing\"] or m2[\"b\"] or 0\n"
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
            "fn ret_void_delete(m map[str]i64) void {\n"
            "    return delete(m, \"k\")\n"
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
            "    m := map[str]i64{\"k\": 1}\n"
            "    ret_void_delete(m)\n"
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

int main() {
    test_lexer_asi_and_keywords();
    test_parser_disambiguation_and_methods();
    test_interface_decls();
    test_builtin_type_set();
    test_intrinsic_and_variadic_any();
    test_typechecker_valid_and_errors();
    test_new_language_features();
    test_arrow_closures();
    test_runtime_gc_direct();
    test_runtime_slice_and_map_gc();
    test_runtime_map_hashing();
    test_runtime_gc_large_allocations();
    test_ir_emission();
    test_builtin_error_and_panic();
    test_try_and_or();
    test_demand_driven_codegen();
    test_gc_frame_sinking();
    test_explicit_void_and_symmetry();
    test_runtime_safety_checks();

    if (g_failures == 0) {
        std::println("All compiler unit tests passed.");
        return 0;
    }
    std::println(stderr, "{} test(s) failed.", g_failures);
    return 1;
}
