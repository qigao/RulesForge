#ifndef RULESFORGE_ENGINE_EXTERNAL_EVAL_HPP
#define RULESFORGE_ENGINE_EXTERNAL_EVAL_HPP

#include "model/value_types.hpp"

#include <optional>
#include <string>
#include <vector>

namespace rulesforge {

enum class ExternalEvalArgumentKind {
  Variable,
  Literal,
  NumericExpression,
};

struct ExternalEvalArgument {
  ExternalEvalArgumentKind kind = ExternalEvalArgumentKind::Variable;
  std::string text;
  ConstraintValue literal = NilValue{};
};

struct ExternalEvalCall {
  std::string predicate_name;
  std::vector<ExternalEvalArgument> arguments;
};

std::optional<ExternalEvalCall> parse_external_eval_call(std::string const &expression);

} // namespace rulesforge

#endif
