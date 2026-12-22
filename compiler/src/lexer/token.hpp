#pragma once

#include "diag/diagnostic.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace baf_lang {

enum class TokenKind {
    Eof,
    Error,
    Semicolon, // explicit ';' or ASI-inserted

    // Identifiers & literals
    Ident,
    IntLit,
    FloatLit,
    StringLit,
    CharLit,

    // Keywords
    KwImport,
    KwPub,
    KwExtern,
    KwIntrinsic,
    KwFn,
    KwType,
    KwStruct,
    KwInterface,
    KwMap,
    KwRange,
    KwVar,
    KwConst,
    KwIf,
    KwElse,
    KwFor,
    KwReturn,
    KwBreak,
    KwContinue,
    KwSwitch,
    KwCase,
    KwDefault,
    KwDefer,
    KwBaf,
    KwAttr,
    KwComptime,
    KwTrue,
    KwFalse,
    KwNil,
    KwTry,
    KwCatch,
    KwOr,

    // Operators & punctuation
    Plus,        // +
    Minus,       // -
    Star,        // *
    Slash,       // /
    Percent,     // %
    Assign,      // =
    FatArrow,    // =>
    ColonAssign, // :=
    PlusAssign,  // +=
    MinusAssign, // -=
    StarAssign,  // *=
    SlashAssign, // /=
    PercentAssign, // %=
    AmpAssign,   // &=
    PipeAssign,  // |=
    CaretAssign, // ^=
    ShlAssign,   // <<=
    ShrAssign,   // >>=
    PlusPlus,    // ++
    MinusMinus,  // --
    Eq,          // ==
    Neq,         // !=
    Lt,          // <
    Le,          // <=
    Gt,          // >
    Ge,          // >=
    AndAnd,      // &&
    OrOr,        // ||
    Bang,        // !
    Amp,         // &
    Pipe,        // |
    Caret,       // ^
    Shl,         // <<
    Shr,         // >>
    LParen,      // (
    RParen,      // )
    LBrace,      // {
    RBrace,      // }
    LBracket,    // [
    RBracket,    // ]
    Comma,       // ,
    Dot,         // .
    Ellipsis,    // ...
    Colon,       // :
    At,          // @
};

struct Token {
    TokenKind kind = TokenKind::Eof;
    SourceSpan span{};
    std::string lexeme;
    uint64_t int_val = 0;
    double float_val = 0.0;
    std::string str_val;
    bool is_asi = false;
};

[[nodiscard]] constexpr std::string_view token_kind_name(TokenKind k) noexcept {
    switch (k) {
    case TokenKind::Eof: return "EOF";
    case TokenKind::Error: return "error";
    case TokenKind::Semicolon: return ";";
    case TokenKind::Ident: return "identifier";
    case TokenKind::IntLit: return "integer";
    case TokenKind::FloatLit: return "float";
    case TokenKind::StringLit: return "string";
    case TokenKind::CharLit: return "char";
    case TokenKind::KwImport: return "import";
    case TokenKind::KwPub: return "pub";
    case TokenKind::KwExtern: return "extern";
    case TokenKind::KwIntrinsic: return "intrinsic";
    case TokenKind::KwFn: return "fn";
    case TokenKind::KwType: return "type";
    case TokenKind::KwStruct: return "struct";
    case TokenKind::KwInterface: return "interface";
    case TokenKind::KwMap: return "map";
    case TokenKind::KwRange: return "range";
    case TokenKind::KwVar: return "var";
    case TokenKind::KwConst: return "const";
    case TokenKind::KwIf: return "if";
    case TokenKind::KwElse: return "else";
    case TokenKind::KwFor: return "for";
    case TokenKind::KwReturn: return "return";
    case TokenKind::KwBreak: return "break";
    case TokenKind::KwContinue: return "continue";
    case TokenKind::KwSwitch: return "switch";
    case TokenKind::KwCase: return "case";
    case TokenKind::KwDefault: return "default";
    case TokenKind::KwDefer: return "defer";
    case TokenKind::KwBaf: return "baf";
    case TokenKind::KwAttr: return "attr";
    case TokenKind::KwComptime: return "comptime";
    case TokenKind::KwTrue: return "true";
    case TokenKind::KwFalse: return "false";
    case TokenKind::KwNil: return "nil";
    case TokenKind::KwTry: return "try";
    case TokenKind::KwCatch: return "catch";
    case TokenKind::KwOr: return "or";
    case TokenKind::Plus: return "+";
    case TokenKind::Minus: return "-";
    case TokenKind::Star: return "*";
    case TokenKind::Slash: return "/";
    case TokenKind::Percent: return "%";
    case TokenKind::Assign: return "=";
    case TokenKind::FatArrow: return "=>";
    case TokenKind::ColonAssign: return ":=";
    case TokenKind::PlusAssign: return "+=";
    case TokenKind::MinusAssign: return "-=";
    case TokenKind::StarAssign: return "*=";
    case TokenKind::SlashAssign: return "/=";
    case TokenKind::PercentAssign: return "%=";
    case TokenKind::AmpAssign: return "&=";
    case TokenKind::PipeAssign: return "|=";
    case TokenKind::CaretAssign: return "^=";
    case TokenKind::ShlAssign: return "<<=";
    case TokenKind::ShrAssign: return ">>=";
    case TokenKind::PlusPlus: return "++";
    case TokenKind::MinusMinus: return "--";
    case TokenKind::Eq: return "==";
    case TokenKind::Neq: return "!=";
    case TokenKind::Lt: return "<";
    case TokenKind::Le: return "<=";
    case TokenKind::Gt: return ">";
    case TokenKind::Ge: return ">=";
    case TokenKind::AndAnd: return "&&";
    case TokenKind::OrOr: return "||";
    case TokenKind::Bang: return "!";
    case TokenKind::Amp: return "&";
    case TokenKind::Pipe: return "|";
    case TokenKind::Caret: return "^";
    case TokenKind::Shl: return "<<";
    case TokenKind::Shr: return ">>";
    case TokenKind::LParen: return "(";
    case TokenKind::RParen: return ")";
    case TokenKind::LBrace: return "{";
    case TokenKind::RBrace: return "}";
    case TokenKind::LBracket: return "[";
    case TokenKind::RBracket: return "]";
    case TokenKind::Comma: return ",";
    case TokenKind::Dot: return ".";
    case TokenKind::Ellipsis: return "...";
    case TokenKind::Colon: return ":";
    case TokenKind::At: return "@";
    }
    return "unknown";
}

} // namespace baf_lang
