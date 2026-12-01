#ifndef RFL_LEXER_HPP
#define RFL_LEXER_HPP

#include "rfl_token.hpp"
#include <optional>
#include <string>
#include <string_view>

class RflLexer {
public:
    RflLexer(std::string_view source, std::string const& file_name);

    RflToken next_token();
    RflLexer(RflLexer const&) = delete;
    RflLexer& operator=(RflLexer const&) = delete;

    std::string const& file_name() const { return file_name_; }

private:
    RflToken scan_normal();
    std::optional<RflToken> skip_whitespace_and_comments();

    RflToken make_token(enum TokenType type, char const* start);

    // Own a terminated input buffer for the re2c EOF sentinel and borrowed token spans.
    std::string source_;
    std::string file_name_;
    char const* cursor_;
    char const* limit_;
    char const* marker_;
    char const* tok_;       // start of current token
    std::size_t line_;
    char const* line_start_; // pointer to start of current line
};

#endif // RFL_LEXER_HPP
