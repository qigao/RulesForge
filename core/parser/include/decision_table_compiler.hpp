#ifndef DECISION_TABLE_COMPILER_HPP
#define DECISION_TABLE_COMPILER_HPP

#include "diagnostics/errors.hpp"
#include "model/rfl_parser_state.hpp"
#include "decision_table.hpp"

#include <cstddef>
#include <string>
#include <vector>

class DecisionTableCompiler {
public:
    static parser_state compile(DecisionTable const& table,
                                std::string const& source_name,
                                std::vector<StructuredError>& errors);
};

#endif  // DECISION_TABLE_COMPILER_HPP
