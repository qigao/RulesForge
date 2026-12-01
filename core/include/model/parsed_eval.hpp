#pragma once

#include "model/value_types.hpp"
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace rulesforge {

class ExpressionDescriptor;

struct EvalReference {
    std::string binding;
    std::string field;
};

using EvalArgument = std::variant<ConstraintValue, EvalReference,
                                  std::shared_ptr<ExpressionDescriptor>>;

struct NativeEvalCall {
    std::string predicate_name;
    std::vector<EvalArgument> arguments;
};

struct ParsedEval {
    // Source spelling is for diagnostics and cache identity, never execution.
    std::string source;
    std::variant<std::shared_ptr<ExpressionDescriptor>, NativeEvalCall> body;
};

} // namespace rulesforge
