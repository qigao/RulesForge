#pragma once
#include "model/parsed_eval.hpp"
#include "rfl_token.hpp"
#include <span>

namespace rulesforge {

// Parse one complete eval body from the original RFL tokens, followed by EOF.
// position identifies the offending token on a syntax error.
ParsedEval parse_eval(std::span<RflToken const> tokens, size_t& position);

} // namespace rulesforge
