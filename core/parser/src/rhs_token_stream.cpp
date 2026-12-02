#include "rhs_parser.hpp"

namespace rulesforge {
RhsParser::TokenStream::TokenStream(std::span<RflToken const> tokens) : tokens_(tokens) {}

RhsParser::Token RhsParser::TokenStream::next() {
    if (has_peeked_) {
        has_peeked_ = false;
        return peeked_;
    }
    size_t const index = cursor_;
    auto raw = tokens_[cursor_];
    if (raw.type != TokenType::TK_EOF) ++cursor_;
    auto emit = [&](Token::Type type) {
        return Token{type, raw.text, raw.line, raw.column, index};
    };
    switch (raw.type) {
        case TokenType::TK_STRING: return emit(Token::TOK_STRING);
        case TokenType::TK_VARIABLE: return emit(Token::TOK_VARIABLE);
        case TokenType::TK_INTEGER: return emit(Token::TOK_INTEGER);
        case TokenType::TK_DOUBLE: return emit(Token::TOK_DOUBLE);
        case TokenType::TK_TRUE: return emit(Token::TOK_TRUE);
        case TokenType::TK_FALSE: return emit(Token::TOK_FALSE);
        case TokenType::TK_LBRACE: return emit(Token::TOK_LBRACE);
        case TokenType::TK_RBRACE: return emit(Token::TOK_RBRACE);
        case TokenType::TK_LPAREN: return emit(Token::TOK_LPAREN);
        case TokenType::TK_RPAREN: return emit(Token::TOK_RPAREN);
        case TokenType::TK_COMMA: return emit(Token::TOK_COMMA);
        case TokenType::TK_DOT: return emit(Token::TOK_DOT);
        case TokenType::TK_ASSIGN: return emit(Token::TOK_ASSIGN);
        case TokenType::TK_PLUS:
        case TokenType::TK_MINUS:
        case TokenType::TK_STAR:
        case TokenType::TK_SLASH:
        case TokenType::TK_MOD:
        case TokenType::TK_CARET:
        case TokenType::TK_QUESTION:
        case TokenType::TK_COLON:
        case TokenType::TK_GT:
        case TokenType::TK_LT:
        case TokenType::TK_GE:
        case TokenType::TK_LE:
        case TokenType::TK_EQ:
        case TokenType::TK_NE:
        case TokenType::TK_BANG:
        case TokenType::TK_OR_OR:
        case TokenType::TK_LBRACKET:
        case TokenType::TK_RBRACKET:
        case TokenType::TK_OPTIONAL_DOT: return emit(Token::TOK_EXPRESSION);
        case TokenType::TK_EOF: return emit(Token::TOK_END);
        case TokenType::TK_AND_AND:
            return emit(raw.text == "&&" ? Token::TOK_EXPRESSION : Token::TOK_IDENTIFIER);
        case TokenType::TK_IN:
            return emit(raw.text == "in" ? Token::TOK_IN : Token::TOK_IDENTIFIER);
        case TokenType::TK_IDENTIFIER:
            if (raw.text == "update") return emit(Token::TOK_UPDATE);
            if (raw.text == "insert") return emit(Token::TOK_INSERT);
            if (raw.text == "insertLogical") return emit(Token::TOK_INSERT_LOGICAL);
            if (raw.text == "retract") return emit(Token::TOK_RETRACT);
            if (raw.text == "halt") return emit(Token::TOK_HALT);
            if (raw.text == "setFocus") return emit(Token::TOK_SET_FOCUS);
            if (raw.text == "if") return emit(Token::TOK_IF);
            if (raw.text == "else") return emit(Token::TOK_ELSE);
            if (raw.text == "for") return emit(Token::TOK_FOR);
            if (raw.text == "while") return emit(Token::TOK_WHILE);
            if (raw.text == "switch") return emit(Token::TOK_SWITCH);
            if (raw.text == "case") return emit(Token::TOK_CASE);
            if (raw.text == "default") return emit(Token::TOK_DEFAULT);
            if (raw.text == "break") return emit(Token::TOK_BREAK);
            if (raw.text == "continue") return emit(Token::TOK_CONTINUE);
            return emit(Token::TOK_IDENTIFIER);
        default:
            // LHS-specific word tokens are ordinary contextual names in action grammar.
            if (raw.type >= TokenType::TK_RULE && raw.type <= TokenType::TK_LENGTH
                    && raw.text.find('-') == std::string_view::npos)
                return emit(Token::TOK_IDENTIFIER);
            return {Token::TOK_ERROR, "Unexpected token in RHS", raw.line, raw.column, index};
    }
}
RhsParser::Token RhsParser::TokenStream::peek() {
    if (!has_peeked_) {
        peeked_ = next();
        has_peeked_ = true;
    }
    return peeked_;
}
RhsParser::Token RhsParser::TokenStream::seek(size_t index) {
    cursor_ = index;
    has_peeked_ = false;
    return next();
}

} // namespace rulesforge
