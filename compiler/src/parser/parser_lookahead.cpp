#include "parser/parser.hpp"

namespace baf_lang {

std::optional<size_t> Parser::skip_type_tokens(size_t idx) const noexcept {
    TokenKind k = peek(idx).kind;
    if (k == TokenKind::Star) {
        return skip_type_tokens(idx + 1);
    }
    if (k == TokenKind::LBracket) {
        // [N]T holds an expression, so skip to the matching bracket.
        size_t j = idx + 1;
        int depth = 1;
        while (depth > 0) {
            TokenKind tk = peek(j).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::LBrace || tk == TokenKind::RBrace ||
                tk == TokenKind::Semicolon) {
                return std::nullopt;
            }
            if (tk == TokenKind::LBracket) {
                ++depth;
            } else if (tk == TokenKind::RBracket) {
                --depth;
            }
            ++j;
        }
        return skip_type_tokens(j);
    }
    if (k == TokenKind::KwMap) {
        if (peek(idx + 1).kind != TokenKind::LBracket) {
            return std::nullopt;
        }
        auto after_key = skip_type_tokens(idx + 2);
        if (!after_key || peek(*after_key).kind != TokenKind::RBracket) {
            return std::nullopt;
        }
        return skip_type_tokens(*after_key + 1);
    }
    if (k == TokenKind::KwFn) {
        if (peek(idx + 1).kind != TokenKind::LParen) {
            return std::nullopt;
        }
        size_t j = idx + 2;
        int depth = 1;
        while (depth > 0) {
            TokenKind tk = peek(j).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::LBrace || tk == TokenKind::RBrace || tk == TokenKind::Semicolon) {
                return std::nullopt;
            }
            if (tk == TokenKind::LParen) {
                ++depth;
            } else if (tk == TokenKind::RParen) {
                --depth;
            }
            ++j;
        }
        if (peek(j).kind == TokenKind::LParen || can_start_type(peek(j).kind)) {
            return skip_return_type_tokens(j);
        }
        return std::nullopt;
    }
    if (k == TokenKind::Ident) {
        size_t j = idx + 1;
        if (peek(j).kind == TokenKind::Dot && peek(j + 1).kind == TokenKind::Ident) {
            j += 2;
        }
        if (peek(j).kind == TokenKind::Lt) {
            int angle_depth = 0;
            int paren_depth = 0;
            int bracket_depth = 0;
            while (true) {
                const Token& tok = peek(j);
                if (tok.kind == TokenKind::Eof) {
                    return std::nullopt;
                }
                if (paren_depth == 0 && bracket_depth == 0) {
                    if (tok.kind == TokenKind::Lt) {
                        ++angle_depth;
                        ++j;
                        continue;
                    }
                    if (tok.kind == TokenKind::Gt) {
                        --angle_depth;
                        ++j;
                        if (angle_depth == 0) {
                            break;
                        }
                        continue;
                    }
                    if (tok.kind == TokenKind::Shr) {
                        if (angle_depth >= 2) {
                            angle_depth -= 2;
                            ++j;
                            if (angle_depth == 0) {
                                break;
                            }
                            continue;
                        }
                        return std::nullopt;
                    }
                }
                if (tok.kind == TokenKind::LParen) {
                    ++paren_depth;
                } else if (tok.kind == TokenKind::RParen) {
                    if (paren_depth == 0) return std::nullopt;
                    --paren_depth;
                } else if (tok.kind == TokenKind::LBracket) {
                    ++bracket_depth;
                } else if (tok.kind == TokenKind::RBracket) {
                    if (bracket_depth == 0) return std::nullopt;
                    --bracket_depth;
                }
                ++j;
            }
        }
        return j;
    }
    return std::nullopt;
}

std::optional<size_t> Parser::skip_return_type_tokens(size_t idx) const noexcept {
    if (peek(idx).kind == TokenKind::LParen) {
        size_t j = idx + 1;
        int depth = 1;
        while (depth > 0) {
            TokenKind tk = peek(j).kind;
            if (tk == TokenKind::Eof || tk == TokenKind::LBrace || tk == TokenKind::RBrace || tk == TokenKind::Semicolon) {
                return std::nullopt;
            }
            if (tk == TokenKind::LParen) {
                ++depth;
            } else if (tk == TokenKind::RParen) {
                --depth;
            }
            ++j;
        }
        return j;
    }
    if (can_start_type(peek(idx).kind)) {
        return skip_type_tokens(idx);
    }
    return std::nullopt;
}

bool Parser::looks_like_arrow_closure() const noexcept {
    if (peek(0).kind != TokenKind::LParen) {
        return false;
    }
    size_t i = 1;
    int paren_depth = 1;
    int bracket_depth = 0;
    while (paren_depth > 0) {
        TokenKind k = peek(i).kind;
        if (k == TokenKind::Eof || k == TokenKind::LBrace || k == TokenKind::RBrace || k == TokenKind::Semicolon) {
            return false;
        }
        if (k == TokenKind::LParen) {
            ++paren_depth;
        } else if (k == TokenKind::RParen) {
            --paren_depth;
        } else if (k == TokenKind::LBracket) {
            ++bracket_depth;
        } else if (k == TokenKind::RBracket) {
            if (bracket_depth == 0) return false;
            --bracket_depth;
        }
        ++i;
    }
    if (peek(i).kind == TokenKind::FatArrow) {
        return true;
    }
    if (auto after_ret = skip_return_type_tokens(i)) {
        return peek(*after_ret).kind == TokenKind::FatArrow;
    }
    return false;
}

bool Parser::looks_like_generic_args() const noexcept {
    if (peek(0).kind != TokenKind::Lt) {
        return false;
    }
    int angle_depth = 0;
    int paren_depth = 0;
    int bracket_depth = 0;
    size_t i = 0;
    while (true) {
        const Token& tok = peek(i);
        if (tok.kind == TokenKind::Eof) {
            return false;
        }
        if (paren_depth == 0 && bracket_depth == 0) {
            if (tok.kind == TokenKind::Lt) {
                ++angle_depth;
                ++i;
                continue;
            }
            if (tok.kind == TokenKind::Gt) {
                --angle_depth;
                ++i;
                if (angle_depth == 0) {
                    break;
                }
                continue;
            }
            if (tok.kind == TokenKind::Shr) {
                if (angle_depth >= 2) {
                    angle_depth -= 2;
                    ++i;
                    if (angle_depth == 0) {
                        break;
                    }
                    continue;
                }
                return false;
            }
        }
        switch (tok.kind) {
        case TokenKind::LParen:
            ++paren_depth;
            break;
        case TokenKind::RParen:
            if (paren_depth == 0) return false;
            --paren_depth;
            break;
        case TokenKind::LBracket:
            ++bracket_depth;
            break;
        case TokenKind::RBracket:
            if (bracket_depth == 0) return false;
            --bracket_depth;
            break;
        case TokenKind::IntLit:
        case TokenKind::Plus:
        case TokenKind::Minus:
        case TokenKind::Slash:
        case TokenKind::Percent:
            // Only an array length can hold these.
            if (bracket_depth == 0) return false;
            break;
        case TokenKind::Ident:
        case TokenKind::Dot:
        case TokenKind::Comma:
        case TokenKind::Star:
        case TokenKind::KwMap:
        case TokenKind::KwFn:
        case TokenKind::Lt:
        case TokenKind::Gt:
        case TokenKind::Shr:
            break;
        default:
            return false;
        }
        ++i;
    }

    TokenKind after = peek(i).kind;
    if (after == TokenKind::LBrace) {
        return allow_struct_lit_;
    }
    switch (after) {
    case TokenKind::LParen:
    case TokenKind::Semicolon:
    case TokenKind::RParen:
    case TokenKind::Comma:
    case TokenKind::RBrace:
    case TokenKind::RBracket:
        return true;
    case TokenKind::Dot:
        return peek(i + 1).kind == TokenKind::Ident;
    default:
        return false;
    }
}

} // namespace baf_lang
