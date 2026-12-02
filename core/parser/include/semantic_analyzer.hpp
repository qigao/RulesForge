#ifndef SEMANTIC_ANALYZER_HPP
#define SEMANTIC_ANALYZER_HPP

#include "model/rfl_parser_state.hpp"
#include "model/rule_bindings.hpp"
#include "diagnostics/errors.hpp"   // For StructuredError

#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <variant>
#include <vector>

// ===================================================================
// == Symbol Table and Scope Definitions
// ===================================================================

/**
 * @struct SymbolInfo
 * @brief Holds information about a bound variable (symbol) in a rule's scope.
 */
struct SymbolInfo {
    ParsedPattern const* pattern;
    int depth;
    std::optional<std::string> source_field_of_binding;
    rulesforge::BindingId id;
};

/**
 * @using SymbolTable
 * @brief Maps a binding name (e.g., "$p") to its SymbolInfo.
 */
using SymbolTable = std::map<std::string, SymbolInfo>;

// ===================================================================
// == SemanticAnalyzer Class Definition
// ===================================================================

// Forward-declare the recursive helper function. It can now use SymbolTable safely.
class SemanticAnalyzer;
void analyze_constraint_node_recursive(ConstraintNode* node, ParsedPattern const& pattern, int depth,
                                       SymbolTable const& existing_symbols, SymbolTable& new_symbols,
                                       SemanticAnalyzer& analyzer, ParsedRule const& rule);

/**
 * @class SemanticAnalyzer
 * @brief Validates the semantic correctness of a parsed RFL Abstract Syntax Tree (AST).
 */
class SemanticAnalyzer {
public:
    explicit SemanticAnalyzer(parser_state& state, std::string const& source_name);

    bool build_and_analyze_declarations();
    bool analyze_rules_and_queries();

    std::vector<StructuredError> const& get_errors() const { return errors_; }

    // Resolve the declared leaf shape, including indexed and nested paths.
    // nullopt means a statically invalid path; FT_Unknown denotes an explicitly
    // dynamic Object or unparameterized container, not a missing declaration.
    std::optional<ParsedField> resolve_field_path(std::string const& type_name,
                                                   std::string_view field,
                                                   ParsedRule const& context,
                                                   std::string_view collect_element_type = {});
    std::optional<ParsedField> resolve_field_path(ParsedPattern const& pattern,
                                                   std::string_view field,
                                                   ParsedRule const& context);

    std::optional<std::string> resolve_type(std::string const& type_name, std::string const& package_ctx,
                                            std::vector<std::string> const& imports_ctx);
    std::optional<EnumValue> resolve_enum_member(rulesforge::EnumMemberReference const& member,
                                                SourcePosition pos, ParsedRule const& context);
    bool resolve_expression_enums(rulesforge::ExpressionDescriptor& expression,
                                  SourcePosition const& pos, ParsedRule const& context);
    void add_error(SourcePosition const& pos, std::string const& message);
    // Declaration IDs are unique within this semantic program, including
    // branches, nested scopes and copied inheritance prefixes.
    rulesforge::BindingId allocate_binding_id() { return next_binding_id_++; }

private:
    void build_schema();
    void analyze_rule(ParsedRule& rule);
    void prepare_query_fields(ParsedQuery& query);
    void analyze_query(ParsedQuery& query);
    void analyze_pattern_list(std::vector<ParsedPattern>& patterns, SymbolTable& symbols, int& depth,
                              ParsedRule const& rule);
    void analyze_pattern(ParsedPattern& pattern, SymbolTable& symbols, ParsedRule const& rule,
                         SourcePosition const& pattern_pos, int depth);
    void analyze_rhs(ParsedRule& rule, rulesforge::RhsBindingScope const& bindings,
                     std::unordered_set<std::string> const& occupied_bindings);

    parser_state& state_;
    std::string source_name_;
    std::vector<StructuredError> errors_;
    std::map<std::string, std::variant<ParsedDeclaration const*, ParsedEnum const*>> type_schemas_;
    ParsedDeclaration number_schema_;
    std::map<std::string, ParsedDeclaration> query_scalar_schemas_;
    rulesforge::BindingId next_binding_id_ = 0;
};

#endif   // SEMANTIC_ANALYZER_HPP

