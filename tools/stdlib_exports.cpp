#include "lexer/lexer.hpp"
#include "parser/parser.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <type_traits>

using namespace baf_lang;

namespace {

std::string symbol_name(const FuncDecl& decl) {
    if (!decl.receiver) return decl.name;
    const TypeExpr* type = decl.receiver->type.get();
    if (const auto* ptr = std::get_if<PointerTypeExpr>(&type->node)) {
        type = ptr->elem.get();
    }
    return std::get<NamedTypeExpr>(type->node).name + "." + decl.name;
}

void write_range(SourceSpan span) {
    std::cout << '[' << span.start.offset << ',' << span.end.offset << ']';
}

void write_exports(const File& file, const std::vector<Token>& tokens) {
    const auto token_at = [&](SourceLoc loc) {
        return std::ranges::lower_bound(tokens, loc.offset, {}, [](const Token& token) {
            return token.span.start.offset;
        });
    };

    for (const auto& decl : file.decls) {
        std::visit([&](const auto& node) {
            if (!node.is_public) return;
            using DeclType = std::decay_t<decltype(node)>;
            auto signature = node.span;
            auto doc_start = signature.start.offset;
            auto name = node.name;

            if constexpr (std::is_same_v<DeclType, FuncDecl>) {
                name = symbol_name(node);
                if (node.body) signature.end = node.body->span.start;
            }
            if constexpr (std::is_same_v<DeclType, StructDecl> || std::is_same_v<DeclType, FuncDecl>) {
                if (!node.attrs.empty()) doc_start = node.attrs.front().span.start.offset;
            }

            // Parser spans can end at an inserted semicolon after the following
            // comment, or include an explicit semicolon. Get the last real token.
            auto last = token_at(signature.end);
            do {
                --last;
            } while (last->kind == TokenKind::Semicolon);
            signature.end = last->span.end;

            constexpr bool is_struct = std::is_same_v<DeclType, StructDecl>;
            constexpr bool is_interface = std::is_same_v<DeclType, InterfaceDecl>;
            constexpr bool is_enum = std::is_same_v<DeclType, EnumDecl>;
            if constexpr (is_struct || is_interface || is_enum) {
                const auto brace = std::find_if(token_at(signature.start), last, [](const Token& token) {
                    return token.kind == TokenKind::LBrace;
                });
                signature.end = brace->span.end;
            }

            std::cout << '[' << std::quoted(name) << ',' << doc_start << ','
                      << signature.start.line << ',';
            write_range(signature);
            if constexpr (is_struct || is_interface || is_enum) {
                std::cout << ",[";
                bool first = true;
                const auto write_member = [&](SourceSpan span) {
                    if (!first) std::cout << ',';
                    write_range(span);
                    first = false;
                };
                if constexpr (is_struct) {
                    for (const auto& field : node.fields) {
                        if (field.is_public) write_member(field.span);
                    }
                    if (std::ranges::any_of(node.fields, [](const StructField& field) {
                            return !field.is_public;
                        })) {
                        if (!first) std::cout << ',';
                        std::cout << "null";
                    }
                } else if constexpr (is_enum) {
                    for (const auto& variant : node.variants) write_member(variant.span);
                } else {
                    for (const auto& method : node.methods) write_member(method.span);
                }
                std::cout << ']';
            }
            std::cout << "]\n";
        }, decl.node);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: stdlib_exports <file.baf>\n";
        return 1;
    }
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) {
        std::cerr << "Could not read " << argv[1] << '\n';
        return 1;
    }
    const std::string source(std::istreambuf_iterator<char>{input}, {});
    DiagnosticEngine diag;
    auto tokens = Lexer(source, diag).tokenize();
    if (!diag.has_errors()) {
        auto file = Parser(tokens, diag).parse_file();
        if (file) {
            write_exports(*file, tokens);
            return 0;
        }
    }
    std::cerr << diag.format_all(argv[1]);
    return 1;
}
