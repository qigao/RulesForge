#ifndef RHS_PARSER_HPP
#define RHS_PARSER_HPP

#include "model/rhs_actions.hpp"
#include "model/rule_bindings.hpp"
#include "expression_descriptor.hpp"
#include "rfl_token.hpp"
#include "diagnostics/errors.hpp"
#include <span>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace rulesforge {

// Parse one already-tokenized action sequence into the existing action tree.
// The final token is EOF at the enclosing rule's end position. No source re-lexing.
class RhsParser {
public:
    static std::vector<CompiledAction> parse(
        std::span<RflToken const> tokens,
        StructuredError& error);

    // Bind one action tree and emit its canonical match-ID order.
    static std::optional<StructuredError> bind_actions(
        std::vector<CompiledAction>& actions,
        RhsBindingScope const& bindings,
        std::unordered_set<std::string> const& occupied_bindings,
        std::unordered_set<std::string> const& globals,
        std::vector<std::string>& match_names);

private:
    struct Token {
        enum Type {
            TOK_UPDATE, TOK_INSERT, TOK_INSERT_LOGICAL, TOK_RETRACT, TOK_HALT, TOK_SET_FOCUS,
            TOK_IF, TOK_ELSE, TOK_FOR, TOK_IN,
            TOK_WHILE, TOK_SWITCH, TOK_CASE, TOK_DEFAULT, TOK_BREAK, TOK_CONTINUE,
            TOK_IDENTIFIER, TOK_VARIABLE, TOK_STRING, TOK_INTEGER, TOK_DOUBLE, TOK_TRUE, TOK_FALSE,
            TOK_LBRACE, TOK_RBRACE, TOK_LPAREN, TOK_RPAREN, TOK_COMMA, TOK_DOT, TOK_ASSIGN,
            TOK_EXPRESSION,
            TOK_END, TOK_ERROR
        };
        Type type;
        std::string_view text; // Borrows the original token text.
        size_t line;
        size_t column;
        size_t index = 0;
    };

    class TokenStream {
    public:
        explicit TokenStream(std::span<RflToken const> tokens);
        Token next();
        Token peek();
        std::span<RflToken const> remaining(size_t index) const { return tokens_.subspan(index); }
        Token seek(size_t index);
    private:
        std::span<RflToken const> tokens_;
        size_t cursor_ = 0;
        Token peeked_;
        bool has_peeked_ = false;
    };

    class Parser {
    public:
        explicit Parser(std::span<RflToken const> tokens);
        std::vector<CompiledAction> parse();
        StructuredError const& error() const { return error_; }
    private:
        CompiledAction parse_action();
        CompiledAction parse_call();
        std::vector<CompiledAction> parse_scoped_actions();
        CompiledAction parse_update();
        CompiledAction parse_insert();
        CompiledAction parse_insert_logical();
        CompiledAction parse_retract();
        CompiledAction parse_halt();
        CompiledAction parse_set_focus();
        CompiledAction parse_if();
        CompiledAction parse_for();
        CompiledAction parse_while();
        CompiledAction parse_switch();
        CompiledAction parse_break();
        CompiledAction parse_continue();
        FieldAssignment parse_value();
        std::vector<FieldAssignment> parse_field_assignments();
        FieldAssignment parse_field_assignment();
        std::optional<ExpressionDescriptor::ScalarSyntax> parse_expression();
        std::shared_ptr<ExpressionDescriptor> compile_expression();
        std::string consume_string(std::string const& message);

        bool match(Token::Type type);
        bool check(Token::Type type);
        Token advance();
        Token consume(Token::Type type, std::string const& message);
        void error(std::string const& message);
        TokenStream stream_;
        Token current_;
        StructuredError error_;
        bool had_error_ = false;
    };
};

} // namespace rulesforge

#endif // RHS_PARSER_HPP
