#pragma once

#include "rhs_parser.hpp"
#include "rfl_lexer.hpp"
#include <map>
#include <unordered_set>

namespace rulesforge::test {

// Standalone action snippets exercise the same token parser and semantic validator
// as complete RFL files. This helper belongs to tests, not the production API.
inline std::vector<CompiledAction> parse_rhs(
    std::string const& source,
    std::map<std::string, int> const& bindings,
    std::string* error_out = nullptr,
    std::unordered_set<std::string> const& globals = {}) {
    RflLexer lexer(source, "<rhs-test>");
    std::vector<RflToken> tokens;
    for (;;) {
        auto token = lexer.next_token();
        tokens.push_back(token);
        if (token.type == TokenType::TK_EOF) break;
    }
    StructuredError error;
    auto actions = RhsParser::parse(tokens, error);
    if (error.message.empty()) {
        RhsBindingScope scope;
        std::unordered_set<std::string> names;
        for (auto const& entry : bindings) {
            names.insert(entry.first);
            scope.emplace(entry.first, BindingKind::Fact);
        }
        std::vector<std::string> match_names;
        if (auto binding_error = RhsParser::bind_actions(actions, scope, names, globals, match_names))
            error = std::move(*binding_error);
    }
    if (error_out) *error_out = error.message.empty() ? std::string{} : error.to_string();
    if (!error.message.empty()) return {};
    return actions;
}

} // namespace rulesforge::test
