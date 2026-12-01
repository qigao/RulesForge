#pragma once

#include "model/value_types.hpp"
#include "model/rule_bindings.hpp"
#include <optional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace rulesforge {

class ExpressionDescriptor;

// A source operand consumed by semantic analysis before execution.
struct EnumMemberReference {
    std::string name;
    size_t line = 0;
    size_t column = 0;

    bool operator==(EnumMemberReference const& other) const { return name == other.name; }
};

struct ScalarReference {
    std::string binding; // Original name, for diagnostics.
    std::string field;   // Full owner-relative path after semantic binding.
    // nullopt = explicit current candidate, invalid_binding_id = unresolved.
    std::optional<BindingId> declaration_id = invalid_binding_id;

    // Syntax/operand shape is independent of lexical ID numbering. RETE
    // sharing additionally compares the lowered physical operand layout.
    bool same_shape(ScalarReference const& other) const {
        return binding == other.binding && field == other.field &&
            declaration_id.has_value() == other.declaration_id.has_value();
    }
};

using ScalarArgument = std::variant<ConstraintValue, ScalarReference,
                                  std::shared_ptr<ExpressionDescriptor>>;

struct NativeEvalCall {
    std::string predicate_name;
    std::vector<ScalarArgument> arguments;
};

struct ParsedEval {
    // Source spelling is for diagnostics and cache identity, never execution.
    std::string source;
    std::variant<std::shared_ptr<ExpressionDescriptor>, NativeEvalCall> body;
};

} // namespace rulesforge
