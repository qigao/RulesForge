#include "eval_parser.hpp"
#include "expression_descriptor.hpp"
#include <stdexcept>
#include <utility>

namespace rulesforge {
namespace {

using Descriptor = ExpressionDescriptor;

Descriptor::ScalarSyntax parse_scalar(std::span<RflToken const> tokens, size_t& position) {
    size_t consumed = 0;
    try {
        auto syntax = Descriptor::parse_tokens(tokens.subspan(position), consumed);
        position += consumed;
        return syntax;
    } catch (...) {
        position += consumed;
        throw;
    }
}

EvalArgument parse_argument(std::span<RflToken const> tokens, size_t& position) {
    auto syntax = parse_scalar(tokens, position);
    auto const& root = syntax.nodes[syntax.root];
    if (root.operation == Descriptor::ScalarOp::Literal)
        return root.literal;
    if (root.operation == Descriptor::ScalarOp::Variable) {
        auto const& variable = syntax.variables[root.argument];
        return EvalReference{variable.binding, variable.field};
    }
    return Descriptor::compile_syntax(std::move(syntax));
}

NativeEvalCall parse_native_call(std::span<RflToken const> tokens, size_t& position) {
    NativeEvalCall call;
    // native.<qualified name>(arguments): a distinct, explicit grammar form.
    ++position;
    do {
        ++position; // dot
        if (tokens[position].type != TokenType::TK_IDENTIFIER)
            throw std::invalid_argument("Expected native predicate name");
        if (!call.predicate_name.empty()) call.predicate_name.push_back('.');
        call.predicate_name.append(tokens[position++].text);
    } while (tokens[position].type == TokenType::TK_DOT);
    if (tokens[position].type != TokenType::TK_LPAREN)
        throw std::invalid_argument("Expected '(' after native predicate name");
    ++position;
    if (tokens[position].type != TokenType::TK_RPAREN) {
        for (;;) {
            call.arguments.push_back(parse_argument(tokens, position));
            if (tokens[position].type != TokenType::TK_COMMA) break;
            ++position;
        }
    }
    if (tokens[position].type != TokenType::TK_RPAREN)
        throw std::invalid_argument("Expected ')' after native predicate arguments");
    ++position;
    return call;
}

} // namespace

ParsedEval parse_eval(std::span<RflToken const> tokens, size_t& position) {
    position = 0;
    if (tokens.front().type == TokenType::TK_EOF)
        throw std::invalid_argument("eval requires an expression");
    ParsedEval result;
    for (auto const& token : tokens) {
        if (token.type == TokenType::TK_EOF) break;
        if (!result.source.empty()) result.source.push_back(' ');
        result.source.append(token.text);
        if (result.source.size() > Descriptor::max_source_bytes)
            throw std::length_error("Eval source limit exceeded");
    }
    if (tokens.front().type == TokenType::TK_IDENTIFIER && tokens.front().text == "native" &&
        tokens[1].type == TokenType::TK_DOT) {
        auto call = parse_native_call(tokens, position);
        if (tokens[position].type != TokenType::TK_EOF)
            throw std::invalid_argument("Trailing eval expression input");
        result.body = std::move(call);
    } else {
        auto syntax = parse_scalar(tokens, position);
        if (tokens[position].type != TokenType::TK_EOF)
            throw std::invalid_argument("Trailing eval expression input");
        result.body = Descriptor::compile_syntax(std::move(syntax));
    }
    return result;
}

} // namespace rulesforge
