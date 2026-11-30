#pragma once

#include "diagnostics/errors.hpp"
#include "model/rfl_parser_state.hpp"

#include <map>
#include <string>
#include <vector>

namespace rulesforge {

bool import_databind_schemas(parser_state& state,
                             std::vector<std::string> const& base_dirs,
                             std::vector<StructuredError>& errors,
                             std::string const& default_source_name);

// Imports `import schema "..."` declarations from an in-memory map of logical schema paths
// (used by browser/WASM and embedded frontends without filesystem access).
bool import_databind_schemas_from_memory(parser_state& state,
                                         std::map<std::string, std::string> const& virtual_schemas,
                                         std::vector<StructuredError>& errors,
                                         std::string const& default_source_name);

// Verifies that internal RFL `declare` / `enum` names do not collide with DataBind `.schema` types.
bool validate_schema_internal_type_names(parser_state const& state,
                                         std::vector<StructuredError>& errors,
                                         std::string const& source_name);

} // namespace rulesforge
