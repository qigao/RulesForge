#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <optional>
#include <variant>
#include <chrono>

#include "text/rfl_strings.hpp"


#include "model/value_types.hpp"
#include "model/fact.hpp"
#include "model/parsed_eval.hpp"
#include "model/rule_bindings.hpp"

namespace rulesforge { class ExpressionDescriptor; }

enum class RhsActionType : uint8_t {
    UPDATE,
    INSERT,
    INSERT_LOGICAL,
    RETRACT,
    HALT,
    SET_FOCUS,
    IF,
    FOR,
    WHILE,
    SWITCH,
    BREAK,
    CONTINUE,
    CALL
};

enum class RhsValueType : uint8_t {
    NUMERIC,      // Compiled numeric expression
    STRING,       // String literal
    VAR_REF,      // Variable reference ($var or $var.field)
    BOOLEAN       // Boolean literal (true/false)
};

struct FieldAssignment {
    std::string field_name;
    std::string_view field_key;
    std::shared_ptr<rulesforge::ExpressionDescriptor> numeric_expr;
    std::string string_literal;
    std::string var_ref;  // Original spelling, for diagnostics.
    std::string ref_binding;
    std::string ref_field;
    std::vector<PathSegment> ref_path;
    rulesforge::BindingAddress ref_address;
    RhsValueType type = RhsValueType::STRING;
    bool has_precomputed_literal = false;
    ConstraintValue precomputed_literal;
    std::optional<rulesforge::EnumMemberReference> enum_member;
};

struct CompiledAction;

struct SwitchCase {
    std::shared_ptr<rulesforge::ExpressionDescriptor> value;  // case value (nullptr for default)
    std::vector<CompiledAction> actions;
    bool is_default = false;
};

struct CompiledAction {
    static constexpr int kDefaultWhileMaxIterations = 1000;
    RhsActionType type = RhsActionType::UPDATE;
    std::string target_var;           // UPDATE/RETRACT diagnostic name
    rulesforge::BindingAddress target_address;
    std::string target_type;          // INSERT type name
    std::vector<FieldAssignment> assignments;
    std::string focus_group;          // SET_FOCUS group name
    std::shared_ptr<rulesforge::ExpressionDescriptor> condition;  // IF/WHILE condition
    std::vector<CompiledAction> then_actions;
    std::vector<CompiledAction> else_actions;
    std::string iter_var;             // FOR loop variable
    std::string iter_source_var;      // FOR source variable ($var)
    std::string iter_source_field;    // FOR field iteration ($var.field)
    std::vector<PathSegment> iter_source_path;
    std::vector<std::string> iter_source_list;  // FOR value list iteration ($a, $b, $c)
    rulesforge::BindingId iterator_id = rulesforge::invalid_binding_id;
    rulesforge::BindingAddress iter_source_address;
    std::vector<rulesforge::BindingAddress> iter_source_addresses;
    std::vector<CompiledAction> body_actions;  // FOR/WHILE body
    int max_iterations = kDefaultWhileMaxIterations; // Maximum permitted WHILE body executions
    std::shared_ptr<rulesforge::ExpressionDescriptor> switch_expr;  // SWITCH expression
    std::vector<SwitchCase> switch_cases;  // SWITCH cases
    std::string script_binding;
    size_t script_binding_index = SIZE_MAX;
    std::vector<FieldAssignment> script_arguments;
    std::string script_result_var;
    rulesforge::BindingId script_result_id = rulesforge::invalid_binding_id;
    // Position of the original action keyword, retained for semantic diagnostics.
    size_t source_line = 0;
    size_t source_column = 0;
};
