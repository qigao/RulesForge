#pragma once

#include "diagnostics/errors.hpp"
#include "model/rfl_parser_state.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace rulesforge {

// In-memory virtual project files for browser/WASM and embedded frontends.
// Keys are logical POSIX-style paths (e.g. "common/types.rfl", "schemas/order.schema").
struct VirtualWorkspace {
    std::map<std::string, std::string> rfl_files;
    std::map<std::string, std::string> schemas;
};

struct FrontendToken {
    std::string kind;
    std::string text;
    std::size_t line = 0;
    std::size_t column = 0;
};

struct FrontendCompileResult {
    bool ok = false;
    std::string package_name;
    std::vector<StructuredError> errors;
    parser_state state;
    // Populated by compile_decision_table_frontend with the generated RFL text.
    std::string generated_rfl;
};

// Compiles RFL source through lexing, Lemon parsing, in-memory multi-file `import`
// resolution, in-memory DataBind `import schema` resolution, AST transformation,
// semantic analysis, and scalar/regex lowering without requiring RETE/engine/Toad.
FrontendCompileResult compile_rfl_frontend(std::string_view source,
                                           std::string const& source_name = "<input>",
                                           VirtualWorkspace const& workspace = {},
                                           std::shared_ptr<ScriptCatalog const> scripts = {});

// Parses a Decision Table CSV string, generates RFL, and validates it through
// compile_rfl_frontend (including any virtual imports or DataBind schemas).
FrontendCompileResult compile_decision_table_frontend(
    std::string_view csv_source,
    std::string const& source_name = "<decision_table.csv>",
    VirtualWorkspace const& workspace = {},
    std::shared_ptr<ScriptCatalog const> scripts = {});

// Tokenizes RFL source using the canonical re2c lexer (including THEN -> RHS mode).
std::vector<FrontendToken> tokenize_rfl_frontend(std::string_view source,
                                                 std::string const& source_name = "<input>");

// Serializes compile diagnostics and symbol metadata into deterministic UTF-8 JSON.
std::string serialize_frontend_result_json(FrontendCompileResult const& result);

// Serializes lexer tokens into deterministic UTF-8 JSON.
std::string serialize_tokens_json(std::vector<FrontendToken> const& tokens);

} // namespace rulesforge
