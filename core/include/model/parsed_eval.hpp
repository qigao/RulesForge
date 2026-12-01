#pragma once

#include "model/value_types.hpp"
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace rulesforge {

class ExpressionDescriptor;

struct ScalarReference {
    std::string binding; // Empty for an unqualified candidate field.
    std::string field;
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
