// re2c --lang c
#include "rfl_lexer.hpp"
#include <cstring>

RflLexer::RflLexer(std::string_view source, std::string const& file_name)
    : source_(source)
    , file_name_(file_name)
    , cursor_(source_.data())
    , limit_(source_.data() + source_.size())
    , marker_(cursor_)
    , tok_(cursor_)
    , line_(1)
    , line_start_(cursor_)
{}

RflToken RflLexer::make_token(enum TokenType type, char const* start) {
    RflToken token{type, {start, static_cast<std::size_t>(cursor_ - start)},
                   line_, static_cast<std::size_t>(start - line_start_ + 1)};
    for (auto p = start; p < cursor_; ++p) {
        if (*p == '\n') { ++line_; line_start_ = p + 1; }
    }
    return token;
}

std::optional<RflToken> RflLexer::skip_whitespace_and_comments() {
    for (;;) {
        char const* start = cursor_;
        /*!re2c
            re2c:define:YYCTYPE  = char;
            re2c:define:YYCURSOR = cursor_;
            re2c:define:YYLIMIT  = limit_;
            re2c:define:YYMARKER = marker_;
            re2c:yyfill:enable   = 0;
            re2c:eof             = 0;

            [ \t\r]+  { continue; }
            "\n"      { line_++; line_start_ = cursor_; continue; }

            "//" [^\n\x00]* { continue; }
            "--" [^\n\x00]* { continue; }
            "#"  [^\n\x00]* { continue; }

            "/*" {
                auto const start_line = line_;
                auto const start_column = static_cast<std::size_t>(start - line_start_ + 1);
                bool closed = false;
                while (cursor_ < limit_) {
                    if (*cursor_ == '\n') { ++line_; line_start_ = cursor_ + 1; }
                    if (*cursor_ == '*' && cursor_ + 1 < limit_ && cursor_[1] == '/') {
                        cursor_ += 2;
                        closed = true;
                        break;
                    }
                    ++cursor_;
                }
                if (!closed)
                    return RflToken{TokenType::TK_ERROR, {start, static_cast<std::size_t>(cursor_ - start)}, start_line, start_column};
                continue;
            }

            * { cursor_ = start; return std::nullopt; }
            $ { cursor_ = start; return std::nullopt; }
        */
    }
}

RflToken RflLexer::next_token() {
    if (auto error = skip_whitespace_and_comments()) return *error;
    if (cursor_ < limit_ && *cursor_ == '\0') {
        auto const* start = cursor_++;
        return make_token(TokenType::TK_ERROR, start);
    }
    return scan_normal();
}

RflToken RflLexer::scan_normal() {
    tok_ = cursor_;
    if (cursor_ >= limit_) return make_token(TokenType::TK_EOF, tok_);

    /*!re2c
        re2c:define:YYCTYPE  = char;
        re2c:define:YYCURSOR = cursor_;
        re2c:define:YYLIMIT  = limit_;
        re2c:define:YYMARKER = marker_;
        re2c:yyfill:enable   = 0;
        re2c:eof             = 0;

        // --- Hyphenated keywords (must come before identifier) ---
        "agenda-group"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_AGENDA_GROUP, tok_); }
        "activation-group" / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ACTIVATION_GROUP, tok_); }
        "entry-point"      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ENTRY_POINT, tok_); }
        "no-loop"          / [^a-zA-Z0-9_] { return make_token(TokenType::TK_NO_LOOP, tok_); }
        "lock-on-active"   / [^a-zA-Z0-9_] { return make_token(TokenType::TK_LOCK_ON_ACTIVE, tok_); }
        "auto-focus"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_AUTO_FOCUS, tok_); }

        // --- Regular keywords ---
        "rule"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_RULE, tok_); }
        "when"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_WHEN, tok_); }
        "then"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_THEN, tok_); }
        "end"        / [^a-zA-Z0-9_] { return make_token(TokenType::TK_END, tok_); }
        "salience"   / [^a-zA-Z0-9_] { return make_token(TokenType::TK_SALIENCE, tok_); }
        "extends"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_EXTENDS, tok_); }
        "timer"      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_TIMER, tok_); }
        "from"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_FROM, tok_); }
        [nN][oO][tT]        / [^a-zA-Z0-9_] { return make_token(TokenType::TK_NOT, tok_); }
        [eE][xX][iI][sS][tT][sS]     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_EXISTS, tok_); }
        "collect"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_COLLECT, tok_); }
        "accumulate" / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ACCUMULATE, tok_); }
        [fF][oO][rR][aA][lL][lL]     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_FORALL, tok_); }
        "eval"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_EVAL, tok_); }
        [iI][nN]         / [^a-zA-Z0-9_] { return make_token(TokenType::TK_IN, tok_); }
        "declare"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_DECLARE, tok_); }
        "enum"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ENUM, tok_); }
        "query"      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_QUERY, tok_); }
        "global"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_GLOBAL, tok_); }
        "package"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_PACKAGE, tok_); }
        "import"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_IMPORT, tok_); }
        [oO][rR]         / [^a-zA-Z0-9_] { return make_token(TokenType::TK_OR, tok_); }
        "nil"        / [^a-zA-Z0-9_] { return make_token(TokenType::TK_NIL, tok_); }
        [tT][rR][uU][eE]       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_TRUE, tok_); }
        [fF][aA][lL][sS][eE]      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_FALSE, tok_); }
        "this"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_THIS, tok_); }
        "unnest"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_UNNEST, tok_); }
        "binary"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_BINARY, tok_); }
        "codec"      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_CODEC, tok_); }
        "enabled"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ENABLED, tok_); }
        "duration"   / [^a-zA-Z0-9_] { return make_token(TokenType::TK_DURATION_KW, tok_); }

        // --- Word operators ---
        [aA][nN][dD] / [^a-zA-Z0-9_] { return make_token(TokenType::TK_AND_AND, tok_); }
        [sS][tT][aA][rR][tT][sS][wW][iI][tT][hH]  / [^a-zA-Z0-9_] { return make_token(TokenType::TK_STARTS_WITH, tok_); }
        [eE][nN][dD][sS][wW][iI][tT][hH]    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_ENDS_WITH, tok_); }
        [lL][eE][nN][gG][tT][hH][iI][sS]    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_LENGTH_IS, tok_); }
        [cC][oO][nN][tT][aA][iI][nN][sS]    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_CONTAINS, tok_); }
        [cC][oO][nN][tT][aA][iI][nN][sS][kK][eE][yY] / [^a-zA-Z0-9_] { return make_token(TokenType::TK_CONTAINS_KEY, tok_); }
        "has_flag"    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_HAS_FLAG, tok_); }
        [mM][aA][tT][cC][hH][eE][sS]     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_MATCHES, tok_); }
        [mM][eE][mM][bB][eE][rR][oO][fF]    / [^a-zA-Z0-9_] { return make_token(TokenType::TK_MEMBER_OF, tok_); }

        // --- Temporal keywords ---
        "after"      / [^a-zA-Z0-9_] { return make_token(TokenType::TK_AFTER, tok_); }
        "before"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_BEFORE, tok_); }
        "within"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_WITHIN, tok_); }
        "of"         / [^a-zA-Z0-9_] { return make_token(TokenType::TK_OF, tok_); }
        "coincides"  / [^a-zA-Z0-9_] { return make_token(TokenType::TK_COINCIDES, tok_); }
        "during"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_DURING, tok_); }

        // --- Window Keywords ---
        "over"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_OVER, tok_); }
        "window"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_WINDOW, tok_); }
        "time"       / [^a-zA-Z0-9_] { return make_token(TokenType::TK_TIME, tok_); }
        "length"     / [^a-zA-Z0-9_] { return make_token(TokenType::TK_LENGTH, tok_); }

        // --- Duration literals (before integers: longest match) ---
        [0-9]+ "ms" { return make_token(TokenType::TK_DURATION, tok_); }
        [0-9]+ "s"  { return make_token(TokenType::TK_DURATION, tok_); }
        [0-9]+ "m" / [^a-zA-Z0-9_] { return make_token(TokenType::TK_DURATION, tok_); }
        [0-9]+ "h"  { return make_token(TokenType::TK_DURATION, tok_); }

        // --- Numeric literals ---
        "-"? (([0-9]+ "." [0-9]* | "." [0-9]+) ([eE] [+-]? [0-9]+)? | [0-9]+ [eE] [+-]? [0-9]+) { return make_token(TokenType::TK_DOUBLE, tok_); }
        "-"? [0-9]+            { return make_token(TokenType::TK_INTEGER, tok_); }

        // --- String literals ---
        ["] ([^"\x00\\] | [\\] .)* ["] { return make_token(TokenType::TK_STRING, tok_); }
        ['] ([^'\x00\\] | [\\] .)* ['] { return make_token(TokenType::TK_STRING, tok_); }

        // --- Variable ($identifier) ---
        "$" [a-zA-Z_] [a-zA-Z0-9_]* { return make_token(TokenType::TK_VARIABLE, tok_); }

        // --- Identifier ---
        [a-zA-Z_] [a-zA-Z0-9_]* { return make_token(TokenType::TK_IDENTIFIER, tok_); }

        // --- Multi-char operators ---
        "==" { return make_token(TokenType::TK_EQ, tok_); }
        "!=" { return make_token(TokenType::TK_NE, tok_); }
        "<=" { return make_token(TokenType::TK_LE, tok_); }
        ">=" { return make_token(TokenType::TK_GE, tok_); }
        "&&" { return make_token(TokenType::TK_AND_AND, tok_); }
        "||" { return make_token(TokenType::TK_OR_OR, tok_); }
        ":=" { return make_token(TokenType::TK_COLON_EQ, tok_); }
        "!." { return make_token(TokenType::TK_BANG_DOT, tok_); }
        ".*" { return make_token(TokenType::TK_DOTSTAR, tok_); }

        // --- Single-char operators ---
        "<"  { return make_token(TokenType::TK_LT, tok_); }
        ">"  { return make_token(TokenType::TK_GT, tok_); }
        "+"  { return make_token(TokenType::TK_PLUS, tok_); }
        "-"  { return make_token(TokenType::TK_MINUS, tok_); }
        "*"  { return make_token(TokenType::TK_STAR, tok_); }
        "/"  { return make_token(TokenType::TK_SLASH, tok_); }
        "!"  { return make_token(TokenType::TK_BANG, tok_); }
        "="  { return make_token(TokenType::TK_ASSIGN, tok_); }
        "%"  { return make_token(TokenType::TK_MOD, tok_); }
        "^"  { return make_token(TokenType::TK_CARET, tok_); }
        "?"  { return make_token(TokenType::TK_QUESTION, tok_); }

        // --- Delimiters ---
        "("  { return make_token(TokenType::TK_LPAREN, tok_); }
        ")"  { return make_token(TokenType::TK_RPAREN, tok_); }
        "["  { return make_token(TokenType::TK_LBRACKET, tok_); }
        "]"  { return make_token(TokenType::TK_RBRACKET, tok_); }
        "{"  { return make_token(TokenType::TK_LBRACE, tok_); }
        "}"  { return make_token(TokenType::TK_RBRACE, tok_); }
        ":"  { return make_token(TokenType::TK_COLON, tok_); }
        ";"  { return make_token(TokenType::TK_SEMICOLON, tok_); }
        ","  { return make_token(TokenType::TK_COMMA, tok_); }
        "."  { return make_token(TokenType::TK_DOT, tok_); }
        "@"  { return make_token(TokenType::TK_AT, tok_); }

        // --- EOF ---
        $    { return make_token(TokenType::TK_EOF, tok_); }

        // --- Error: unexpected character ---
        *    { return make_token(TokenType::TK_ERROR, tok_); }
    */
}

