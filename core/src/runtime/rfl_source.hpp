#pragma once

#include "diagnostics/errors.hpp"
#include "model/rfl_parser_state.hpp"

#include <optional>

namespace rulesforge::detail {

std::optional<parser_state> prepare_rfl_source(std::string const& input, std::string const& source,
                                               std::vector<StructuredError>& errors,
                                               std::shared_ptr<ScriptCatalog const> scripts);

} // namespace rulesforge::detail
