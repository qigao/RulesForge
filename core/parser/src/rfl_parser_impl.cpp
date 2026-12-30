#include "rfl_parser_impl.hpp"
#include "rfl_lexer.hpp"
#include "rfl_token.hpp"
#include "rhs_parser.hpp"
#include "eval_parser.hpp"
#include "expression_descriptor.hpp"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>

// Lemon-generated rulesforge/parser interface (compiled as C++ via LANGUAGE CXX)
// %extra_context passes ctx at alloc time, not per-parse call.
void* RflParseAlloc(void* (*mallocProc)(size_t), RflParserContext* ctx);
void  RflParseFree(void* parser, void (*freeProc)(void*));
void  RflParse(void* parser, int tokenType, RflLemonToken token);

// Map TokenType enum to Lemon token IDs.
// Lemon generates TK_xxx constants in rfl_grammar_lemon.h.
// Since we used %token_prefix TK_, the generated constants match our enum names.
#include "rfl_grammar_lemon.h"

static int token_type_to_lemon_id(enum TokenType t) {
    switch (t) {
        case TokenType::TK_INTEGER:          return TOK_INTEGER;
        case TokenType::TK_DOUBLE:           return TOK_DOUBLE;
        case TokenType::TK_STRING:           return TOK_STRING;
        case TokenType::TK_DURATION:         return TOK_DURATION;
        case TokenType::TK_IDENTIFIER:       return TOK_IDENTIFIER;
        case TokenType::TK_VARIABLE:         return TOK_VARIABLE;
        case TokenType::TK_RULE:             return TOK_RULE;
        case TokenType::TK_WHEN:             return TOK_WHEN;
        case TokenType::TK_THEN:             return TOK_THEN;
        case TokenType::TK_END:              return TOK_END;
        case TokenType::TK_SALIENCE:         return TOK_SALIENCE;
        case TokenType::TK_AGENDA_GROUP:     return TOK_AGENDA_GROUP;
        case TokenType::TK_ACTIVATION_GROUP: return TOK_ACTIVATION_GROUP;
        case TokenType::TK_FROM:             return TOK_FROM;
        case TokenType::TK_NOT:              return TOK_NOT;
        case TokenType::TK_EXISTS:           return TOK_EXISTS;
        case TokenType::TK_COLLECT:          return TOK_COLLECT;
        case TokenType::TK_ACCUMULATE:       return TOK_ACCUMULATE;
        case TokenType::TK_FORALL:           return TOK_FORALL;
        case TokenType::TK_EVAL:             return TOK_EVAL;
        case TokenType::TK_ENTRY_POINT:      return TOK_ENTRY_POINT;
        case TokenType::TK_IN:              return TOK_IN;
        case TokenType::TK_DECLARE:          return TOK_DECLARE;
        case TokenType::TK_ENUM:             return TOK_ENUM;
        case TokenType::TK_QUERY:            return TOK_QUERY;
        case TokenType::TK_RETURNS:          return TOK_RETURNS;
        case TokenType::TK_INTO:             return TOK_INTO;
        case TokenType::TK_PACKAGE:          return TOK_PACKAGE;
        case TokenType::TK_IMPORT:           return TOK_IMPORT;
        case TokenType::TK_OR:               return TOK_OR;
        case TokenType::TK_NIL:              return TOK_NIL;
        case TokenType::TK_TRUE:             return TOK_TRUE;
        case TokenType::TK_FALSE:            return TOK_FALSE;
        case TokenType::TK_THIS:             return TOK_THIS;
        case TokenType::TK_UNNEST:           return TOK_UNNEST;
        case TokenType::TK_NO_LOOP:          return TOK_NO_LOOP;
        case TokenType::TK_LOCK_ON_ACTIVE:   return TOK_LOCK_ON_ACTIVE;
        case TokenType::TK_ENABLED:          return TOK_ENABLED;
        case TokenType::TK_AUTO_FOCUS:       return TOK_AUTO_FOCUS;
        case TokenType::TK_STARTS_WITH:      return TOK_STARTS_WITH;
        case TokenType::TK_ENDS_WITH:        return TOK_ENDS_WITH;
        case TokenType::TK_LENGTH_IS:        return TOK_LENGTH_IS;
        case TokenType::TK_CONTAINS:         return TOK_CONTAINS;
        case TokenType::TK_HAS_FLAG:         return TOK_HAS_FLAG;
        case TokenType::TK_MATCHES:          return TOK_MATCHES;
        case TokenType::TK_AFTER:            return TOK_AFTER;
        case TokenType::TK_BEFORE:           return TOK_BEFORE;
        case TokenType::TK_WITHIN:           return TOK_WITHIN;
        case TokenType::TK_OF:               return TOK_OF;
        case TokenType::TK_COINCIDES:        return TOK_COINCIDES;
        case TokenType::TK_OVER:             return TOK_OVER;
        case TokenType::TK_WINDOW:           return TOK_WINDOW;
        case TokenType::TK_TIME:             return TOK_TIME;
        case TokenType::TK_LENGTH:           return TOK_LENGTH;
        case TokenType::TK_EQ:              return TOK_EQ;
        case TokenType::TK_NE:              return TOK_NE;
        case TokenType::TK_LT:              return TOK_LT;
        case TokenType::TK_GT:              return TOK_GT;
        case TokenType::TK_LE:              return TOK_LE;
        case TokenType::TK_GE:              return TOK_GE;
        case TokenType::TK_AND_AND:          return TOK_AND_AND;
        case TokenType::TK_OR_OR:            return TOK_OR_OR;
        case TokenType::TK_BANG:             return TOK_BANG;
        case TokenType::TK_OPTIONAL_DOT:         return TOK_OPTIONAL_DOT;
        case TokenType::TK_LPAREN:           return TOK_LPAREN;
        case TokenType::TK_RPAREN:           return TOK_RPAREN;
        case TokenType::TK_LBRACKET:         return TOK_LBRACKET;
        case TokenType::TK_RBRACKET:         return TOK_RBRACKET;
        case TokenType::TK_COLON:            return TOK_COLON;
        case TokenType::TK_COMMA:            return TOK_COMMA;
        case TokenType::TK_DOT:              return TOK_DOT;
        case TokenType::TK_DOTSTAR:          return TOK_DOTSTAR;
        case TokenType::TK_PLUS:            return TOK_PLUS;
        case TokenType::TK_MINUS:           return TOK_MINUS;
        // Operators parsed by the scalar or action grammar.
        case TokenType::TK_STAR:
        case TokenType::TK_SLASH:
        case TokenType::TK_LBRACE:
        case TokenType::TK_RBRACE:
        case TokenType::TK_ASSIGN:
        case TokenType::TK_MOD:
        case TokenType::TK_CARET:
        case TokenType::TK_QUESTION:         return -1;
        case TokenType::TK_BINARY:           return TOK_IDENTIFIER;
        case TokenType::TK_CODEC:            return TOK_IDENTIFIER;
        case TokenType::TK_CONTAINS_KEY:     return TOK_CONTAINS_KEY;
        case TokenType::TK_EOF:              return 0; // Lemon uses 0 for EOF
        case TokenType::TK_ERROR:            return 0;
    }
    return 0;
}

namespace {
using Descriptor = rulesforge::ExpressionDescriptor;

bool is_comparison(TokenType type) {
    switch (type) {
        case TokenType::TK_EQ: case TokenType::TK_NE:
        case TokenType::TK_GT: case TokenType::TK_LT:
        case TokenType::TK_GE: case TokenType::TK_LE:
        case TokenType::TK_CONTAINS: case TokenType::TK_CONTAINS_KEY:
        case TokenType::TK_MATCHES: case TokenType::TK_STARTS_WITH:
        case TokenType::TK_ENDS_WITH: case TokenType::TK_LENGTH_IS:
        return true;
        default: return false;
    }
}

bool ends_operand(TokenType type) {
    switch (type) {
        case TokenType::TK_COMMA: case TokenType::TK_RPAREN:
        case TokenType::TK_AND_AND: case TokenType::TK_OR_OR: case TokenType::TK_OR:
        case TokenType::TK_THEN: case TokenType::TK_END: case TokenType::TK_EOF:
            return true;
        default: return false;
    }
}

ParsedConstraint parse_comparison_operand(std::span<RflToken const> tokens, size_t& position) {
    ParsedConstraint operand;
    auto syntax = Descriptor::parse_tokens(tokens, position, Descriptor::Scope::PredicateOperand);
    if (tokens[position].type != TokenType::TK_EOF)
        throw std::invalid_argument("Unexpected token after comparison operand");
    auto& root = syntax.nodes[syntax.root];
    if (root.operation == Descriptor::ScalarOp::Literal) {
        operand.right_literal = std::move(root.literal);
    } else if (root.operation == Descriptor::ScalarOp::EnumMember) {
        operand.right_enum_member = std::move(syntax.enum_members[root.argument]);
    } else if (root.operation == Descriptor::ScalarOp::Variable) {
        auto const& variable = syntax.variables[root.argument];
        operand.right_bound_field = rulesforge::ScalarReference{variable.binding, variable.field};
    } else {
        operand.right_arith_program = Descriptor::compile_syntax(std::move(syntax));
    }
    return operand;
}

 // Read one parenthesized expression body, including a synthetic EOF at
 // the closing token. Used by eval and aggregate argument parsing alike.
 std::vector<RflToken> read_expression_body(RflLexer& lexer, RflToken& at, bool opened = false) {
    if (!opened) at = lexer.next_token();
    if (at.type != TokenType::TK_LPAREN)
        throw std::invalid_argument("Expected '(' before expression");
    std::vector<RflToken> body;
    size_t depth = 1, bytes = 0;
    while (depth != 0) {
        at = lexer.next_token();
        if (at.type == TokenType::TK_EOF || at.type == TokenType::TK_ERROR)
            throw std::invalid_argument("Invalid or unterminated expression");
        if (at.type == TokenType::TK_LPAREN) ++depth;
        else if (at.type == TokenType::TK_RPAREN) --depth;
        if (depth == 0) break;
        if (at.text.size() > Descriptor::max_source_bytes - bytes)
            throw std::length_error("Expression source limit exceeded");
        bytes += at.text.size();
        body.push_back(at);
    }
    body.push_back({TokenType::TK_EOF, {}, at.line, at.column});
    return body;
 }
// read_expression_body always terminates the vector with an EOF token.
void parse_group_by(std::vector<RflToken> const& body, size_t& position, ParsedAccumulate& call) {
    auto const limit = body.front().text;
    if (body.front().type != TokenType::TK_INTEGER)
        throw std::invalid_argument("group_by requires a positive group limit");
    std::uint32_t maximum = 0;
    auto const end = limit.data() + limit.size();
    auto const parsed = std::from_chars(limit.data(), end, maximum);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !maximum)
        throw std::invalid_argument("Invalid group_by limit");
    call.max_groups = maximum;
    constexpr size_t max_group_fields = 8;
    position = 1;
    do {
        if (body[position].type != TokenType::TK_COMMA)
            throw std::invalid_argument("Expected comma before group_by field");
        ++position;
        if (body[position].type != TokenType::TK_IDENTIFIER)
            throw std::invalid_argument("Expected group_by field name");
        auto const key = body[position].text;
        if (key == "this" || key == "result" || key == "value" || key == "intValue" ||
            key == "longValue" || key == "floatValue" || key == "doubleValue" ||
            call.group_fields.size() == max_group_fields ||
            std::find(call.group_fields.begin(), call.group_fields.end(), key) != call.group_fields.end())
            throw std::invalid_argument("group_by requires 1 to 8 distinct non-result fields");
        call.group_fields.emplace_back(key);
        ++position;
    } while (body[position].type != TokenType::TK_EOF);
}
} // namespace

parser_state rfl_parse_lemon(std::string_view input,
                             std::string const& source_name,
                             std::vector<StructuredError>& out_errors) {
    RflParserContext ctx;
    ctx.source_name = source_name;

    RflLexer lexer(input, source_name);
    void* parser = RflParseAlloc(malloc, &ctx);

    // Distinguish query declarations from calls in the LHS.
    bool in_conditions = false;
    bool reading_query_returns = false;
    bool reading_query_arguments = false;
    bool reading_query_name = false;
    // The comma at depth one separates the aggregate source pattern from
    // its function. Inner pattern constraints/window arguments stay Lemon tokens.
    std::optional<size_t> aggregate_source_depth;
    std::optional<RflToken> pending;
    for (;;) {
        RflToken tok = pending ? *std::exchange(pending, std::nullopt) : lexer.next_token();
        if ((reading_query_name || reading_query_arguments) && !tok.text.empty()) {
            auto identifier_start = [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
            };
            if (identifier_start(tok.text.front()) &&
                std::all_of(tok.text.begin() + 1, tok.text.end(), [&](char c) {
                    return identifier_start(c) || (c >= '0' && c <= '9');
                })) {
                tok.type = TokenType::TK_IDENTIFIER;
            }
            reading_query_name = false;
        }
        if (tok.type == TokenType::TK_WHEN) {
            in_conditions = true;
        } else if (tok.type == TokenType::TK_QUERY) {
            reading_query_arguments = in_conditions;
            reading_query_name = !in_conditions;
        } else if (tok.type == TokenType::TK_RETURNS) {
            reading_query_returns = true;
        } else if (tok.type == TokenType::TK_RPAREN && reading_query_returns) {
            reading_query_returns = false;
            in_conditions = true;
        } else if (tok.type == TokenType::TK_THEN || tok.type == TokenType::TK_END) {
            in_conditions = false;
        }

        if (tok.type == TokenType::TK_ERROR) {
            ctx.add_error(tok.line, tok.column,
                "Unexpected character: '" + std::string(tok.text) + "'");
            continue;
        }

        if (reading_query_arguments && tok.type == TokenType::TK_LPAREN) {
            reading_query_arguments = false;
            std::vector<RflToken> body;
            std::size_t offset = 0;
            RflToken at = tok;
            try {
                body = read_expression_body(lexer, at, true);
                std::vector<rulesforge::ScalarArgument> arguments;
                while (body[offset].type != TokenType::TK_EOF) {
                    std::size_t consumed = 0;
                    auto syntax = Descriptor::parse_tokens(std::span(body).subspan(offset), consumed);
                    arguments.push_back(Descriptor::lower_argument(std::move(syntax)));
                    offset += consumed;
                    if (body[offset].type == TokenType::TK_EOF) break;
                    if (body[offset].type != TokenType::TK_COMMA ||
                        body[offset + 1].type == TokenType::TK_EOF) {
                        throw std::invalid_argument("Expected another query argument after ','");
                    }
                    ++offset;
                }
                auto const index = ctx.query_arguments.size();
                ctx.query_arguments.push_back(std::move(arguments));
                RflParse(parser, TOK_QUERY_ARGUMENTS,
                    {tok.text.data(), tok.text.size(), tok.line, tok.column, index});
            } catch (std::logic_error const& error) {
                if (offset < body.size()) at = body[offset];
                ctx.add_error(at.line, at.column, error.what());
                ctx.failed = true;
                break;
            }
            continue;
        }

        bool aggregate_separator = false;
        if (in_conditions && tok.type == TokenType::TK_ACCUMULATE) {
            aggregate_source_depth = 0;
        } else if (aggregate_source_depth) {
            if (tok.type == TokenType::TK_LPAREN) ++*aggregate_source_depth;
            else if (tok.type == TokenType::TK_RPAREN) {
                if (*aggregate_source_depth <= 1) aggregate_source_depth.reset();
                else --*aggregate_source_depth;
            } else if (tok.type == TokenType::TK_COMMA && *aggregate_source_depth == 1) {
                aggregate_separator = true;
                aggregate_source_depth.reset();
            }
        }

        int lemon_id = token_type_to_lemon_id(tok.type);
        if (lemon_id < 0) {
            ctx.add_error(tok.line, tok.column, "Unexpected token outside rule actions");
            break;
        }
        RflLemonToken ltok{tok.text.data(), tok.text.size(), tok.line, tok.column, 0};
        RflParse(parser, lemon_id, ltok);

        if (ctx.in_pattern_constraints && is_comparison(tok.type) && !ctx.failed) {
            std::vector<RflToken> operand;
            std::vector<TokenType> closing;
            size_t bytes = 0;
            for (;;) {
                auto const part = lexer.next_token();
                if (closing.empty() && ends_operand(part.type)) {
                    pending = part;
                    operand.push_back({TokenType::TK_EOF, {}, part.line, part.column});
                    break;
                }
                if (part.type == TokenType::TK_ERROR || part.type == TokenType::TK_EOF ||
                    part.type == TokenType::TK_THEN || part.type == TokenType::TK_END) {
                    ctx.add_error(part.line, part.column, "Invalid or unterminated comparison operand");
                    ctx.failed = true;
                    break;
                }
                switch (part.type) {
                    case TokenType::TK_LPAREN: closing.push_back(TokenType::TK_RPAREN); break;
                    case TokenType::TK_LBRACKET: closing.push_back(TokenType::TK_RBRACKET); break;
                    case TokenType::TK_RPAREN:
                    case TokenType::TK_RBRACKET:
                        if (closing.empty() || closing.back() != part.type) {
                            ctx.add_error(part.line, part.column, "Mismatched comparison operand delimiter");
                            ctx.failed = true;
                        } else closing.pop_back();
                        break;
                    default: break;
                }
                if (ctx.failed) break;
                if (part.text.size() > Descriptor::max_source_bytes - bytes) {
                    ctx.add_error(part.line, part.column, "Comparison operand source limit exceeded");
                    ctx.failed = true;
                    break;
                }
                bytes += part.text.size();
                operand.push_back(part);
            }
            if (ctx.failed) break;
            size_t position = 0;
            try {
                auto parsed = parse_comparison_operand(operand, position);
                size_t const index = ctx.comparison_operands.size();
                ctx.comparison_operands.push_back(std::move(parsed));
                auto const& start = operand.front();
                RflParse(parser, TOK_COMPARISON_OPERAND,
                    {ltok.text, ltok.text_len, start.line, start.column, index});
            } catch (std::logic_error const& error) {
                auto const& at = operand[position];
                ctx.add_error(at.line, at.column, error.what());
                ctx.failed = true;
                break;
            }
        }

        if (aggregate_separator && !ctx.failed) {
            auto const function = lexer.next_token();
            if (function.type != TokenType::TK_IDENTIFIER) {
                ctx.add_error(function.line, function.column, "Expected aggregate function name");
                break;
            }
            std::vector<RflToken> body;
            RflToken at = function;
            size_t position = 0;
            try {
                body = read_expression_body(lexer, at);
                auto const name = function.text;
                bool const has_argument = body.front().type != TokenType::TK_EOF;
                if (name == "count") {
                    if (has_argument) throw std::invalid_argument("count() takes no argument");
                } else {
                    if (name != "sum" && name != "avg" && name != "min" && name != "max")
                        throw std::invalid_argument("Unknown aggregate function '" + std::string(name) + "'");
                    if (!has_argument) throw std::invalid_argument("Numeric aggregate requires an argument");
                }
                ParsedAccumulate call;
                call.function = name;
                if (has_argument) {
                    auto syntax = Descriptor::parse_tokens(body, position, Descriptor::Scope::CandidateFields);
                    if (body[position].type != TokenType::TK_EOF)
                        throw std::invalid_argument("Unexpected token after aggregate argument");
                    call.argument = Descriptor::lower_argument(std::move(syntax));
                }
                pending = lexer.next_token();
                if (pending->type == TokenType::TK_IDENTIFIER && pending->text == "group_by") {
                    pending.reset();
                    position = 0;
                    body.clear();
                    body = read_expression_body(lexer, at);
                    parse_group_by(body, position, call);
                }
                size_t const index = ctx.aggregate_calls.size();
                ctx.aggregate_calls.push_back(std::move(call));
                RflParse(parser, TOK_AGGREGATE_CALL,
                    {function.text.data(), function.text.size(), function.line, function.column, index});
            } catch (std::logic_error const& error) {
                if (!body.empty()) at = body[position];
                ctx.add_error(at.line, at.column, error.what());
                ctx.failed = true;
                break;
            }
        }

        if (tok.type == TokenType::TK_EVAL && !ctx.failed) {
            std::vector<RflToken> body;
            RflToken at = tok;
            size_t position = 0;
            try {
                body = read_expression_body(lexer, at);
                auto parsed = rulesforge::parse_eval(body, position);
                size_t const index = ctx.eval_bodies.size();
                ctx.eval_bodies.push_back(std::move(parsed));
                RflParse(parser, TOK_EVAL_BODY, {ltok.text, ltok.text_len, ltok.line, ltok.column, index});
            } catch (std::logic_error const& error) {
                if (!body.empty()) at = body[position];
                ctx.add_error(at.line, at.column, error.what());
                ctx.failed = true;
                break;
            }
        }

        if (tok.type == TokenType::TK_THEN && !ctx.failed) {
            // Find the rule boundary using the same lexer as the LHS and action parser.
            // Strings/comments cannot produce END; nested delimiters cannot terminate a rule.
            std::vector<TokenType> closing;
            std::vector<RflToken> actions;
            auto previous = TokenType::TK_THEN;
            for (;;) {
                tok = lexer.next_token();
                if (tok.type == TokenType::TK_ERROR || tok.type == TokenType::TK_EOF) {
                    ctx.add_error(tok.line, tok.column, tok.type == TokenType::TK_EOF
                        ? "Unterminated rule actions; expected end"
                        : "Invalid token in rule actions: " + std::string(tok.text));
                    ctx.failed = true;
                    break;
                }
                if (tok.type == TokenType::TK_END && closing.empty() && previous != TokenType::TK_DOT) {
                    // The borrowed token texts live until this parser invocation finishes.
                    // Compile the action tree once; semantic binding is a separate pass.
                    actions.push_back({TokenType::TK_EOF, {}, tok.line, tok.column});
                    StructuredError action_error;
                    ctx.current_rule.compiled_actions = rulesforge::RhsParser::parse(actions, action_error);
                    if (!action_error.message.empty()) {
                        ctx.add_error(action_error.line, action_error.column, action_error.message);
                        ctx.failed = true;
                        break;
                    }
                    RflParse(parser, TOK_END, {tok.text.data(), tok.text.size(), tok.line, tok.column, 0});
                    break;
                }
                switch (tok.type) {
                    case TokenType::TK_LBRACE: closing.push_back(TokenType::TK_RBRACE); break;
                    case TokenType::TK_LPAREN: closing.push_back(TokenType::TK_RPAREN); break;
                    case TokenType::TK_LBRACKET: closing.push_back(TokenType::TK_RBRACKET); break;
                    case TokenType::TK_RBRACE:
                    case TokenType::TK_RPAREN:
                    case TokenType::TK_RBRACKET:
                        if (closing.empty() || closing.back() != tok.type) {
                            ctx.add_error(tok.line, tok.column, "Mismatched action delimiter");
                            ctx.failed = true;
                        } else closing.pop_back();
                        break;
                    default: break;
                }
                if (ctx.failed) break;
                actions.push_back(tok);
                previous = tok.type;
            }
        }

        if (tok.type == TokenType::TK_EOF || ctx.failed) break;

        // Bail early on too many errors
        if (ctx.errors.size() > 50) {
            ctx.add_error(tok.line, tok.column, "Too many errors, aborting parse");
            break;
        }
    }

    RflParseFree(parser, free);

    out_errors = std::move(ctx.errors);
    return std::move(ctx.state);
}
